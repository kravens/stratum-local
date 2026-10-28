#include "stratum-local/hashrate_splitter.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"
#include <cstring>
#include <algorithm>
#include <limits>

namespace stratum_local {

namespace {

kj::Promise<void> readExact(kj::AsyncInputStream& stream, uint8_t* buffer, size_t remaining) {
    return stream.read(buffer, 1, remaining).then([&stream, buffer, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Stream disconnected unexpectedly");
        }
        if (amount >= remaining) {
            return kj::READY_NOW;
        }
        return readExact(stream, buffer + amount, remaining - amount);
    });
}

kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, capnp::MessageBuilder& msg) {
    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    uint32_t len = static_cast<uint32_t>(bytes.size());
    uint32_t len_be = htonl(len);

    auto buffer = kj::heapArray<uint8_t>(4 + len);
    std::memcpy(buffer.begin(), &len_be, 4);
    std::memcpy(buffer.begin() + 4, bytes.begin(), len);

    auto slice = buffer.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

} // anonymous namespace

HashrateSplitter::HashrateSplitter(kj::AsyncIoContext& context, SplitterConfig config)
    : m_context(context),
      m_config(std::move(config)) {

    for (size_t i = 0; i < m_config.routes.size(); ++i) {
        auto u = std::make_unique<UpstreamState>();
        u->index = i;
        u->config = m_config.routes[i];
        m_upstreams.push_back(std::move(u));
    }

    m_downstream_server = std::make_unique<StratumTcpServer>(m_config.listen_endpoint.port);
    m_downstream_server->setServerIdentity(m_config.server_identity);
    m_downstream_server->setServerAgent(m_config.server_agent);
    m_downstream_server->setTimer(&m_context.provider->getTimer());
    m_downstream_server->enablePeriodicMiningTicker();
    m_downstream_server->setVardiffEngine(std::make_shared<VardiffEngine>(m_config.vardiff));
    m_downstream_server->setInactivityTimeout(m_config.inactivity_timeout_seconds);

    m_downstream_server->setRegisterCallback([this](std::shared_ptr<ClientSession> session, const stratum::capnp::RegisterRequest::Reader& req) {
        onClientRegister(session, req);
    });

    m_downstream_server->setCustomJobProvider([this](const ClientSession& session) {
        return onClientGetJob(session);
    });

    m_downstream_server->setDisconnectCallback([this](uint32_t session_id) {
        onClientDisconnect(session_id);
    });

    m_downstream_server->setAsyncShareCallback([this](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<ClientSession> session) -> kj::Promise<StratumTcpServer::ShareResult> {
        return handleDownstreamShare(share, session);
    });

    m_downstream_server->setNetworkMagic(m_config.magic);
    m_downstream_server->slicer().set_base({}, 8, 1, 1);
}

HashrateSplitter::~HashrateSplitter() {
    stop();
}

void HashrateSplitter::stop() {
    m_running.store(false);
    for (auto& u : m_upstreams) {
        u->connected = false;
        u->stream = nullptr;
    }
    m_downstream_receiver = nullptr;
}

bool HashrateSplitter::isUpstreamConnected(size_t idx) const {
    if (idx < m_upstreams.size()) {
        return m_upstreams[idx]->connected;
    }
    return false;
}

size_t HashrateSplitter::activeWorkersOnUpstream(size_t idx) const {
    std::lock_guard<std::mutex> lock(m_routes_mutex);
    if (idx < m_upstreams.size()) {
        return m_upstreams[idx]->worker_count;
    }
    return 0;
}

uint64_t HashrateSplitter::allocatedHashrateOnUpstream(size_t idx) const {
    std::lock_guard<std::mutex> lock(m_routes_mutex);
    if (idx < m_upstreams.size()) {
        return m_upstreams[idx]->allocated_hashrate;
    }
    return 0;
}

kj::Promise<void> HashrateSplitter::start() {
    for (size_t i = 0; i < m_upstreams.size(); ++i) {
        connectUpstream(i).detach([](kj::Exception&&) {});
    }
    return listenDownstream();
}

kj::Promise<void> HashrateSplitter::connectUpstream(size_t idx) {
    if (!m_running.load() || idx >= m_upstreams.size()) {
        return kj::READY_NOW;
    }

    auto& u = *m_upstreams[idx];
    SL_LOG_INFO("[SPLITTER] Connecting to upstream[" << idx << "]: " << u.config.endpoint.to_string());

    return u.config.endpoint.connect(m_context)
        .then([this, idx](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            auto& u = *m_upstreams[idx];
            u.stream = kj::mv(stream);
            u.connected = true;
            SL_LOG_INFO("[SPLITTER] Connected to upstream[" << idx << "]: " << u.config.endpoint.to_string());

            // Send RegisterRequest
            ::capnp::MallocMessageBuilder reg_msg;
            auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
            auto req = root.initRegisterRequest();
            req.setUserIdentity("stratum-splitter");
            req.setNominalHashRate(m_config.nominal_hashrate);
            req.setUserAgent(m_config.user_agent);

            return writeFrame(*u.stream, reg_msg);
        })
        .then([this, idx]() -> kj::Promise<void> {
            auto& u = *m_upstreams[idx];
            return readExact(*u.stream, u.len_buf, 4);
        })
        .then([this, idx]() -> kj::Promise<void> {
            auto& u = *m_upstreams[idx];
            uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(u.len_buf));
            if (length == 0 || length > MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
                return KJ_EXCEPTION(FAILED, "Invalid frame length from upstream");
            }

            auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
            auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());

            return readExact(*u.stream, bytes_ptr, length)
                .then([this, idx, words = kj::mv(words)]() mutable -> kj::Promise<void> {
                    capnp::FlatArrayMessageReader reader(words);
                    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
                    if (msg.isRegisterResponse()) {
                        auto resp = msg.getRegisterResponse();
                        auto& u = *m_upstreams[idx];
                        ValidatedRegisterResponse vrr;
                        std::string val_err;
                        if (!MessageValidator::validateRegisterResponse(resp, vrr, val_err)) {
                            SL_LOG_ERROR("[SPLITTER] " << u.name() << " invalid RegisterResponse: " << val_err);
                            return KJ_EXCEPTION(FAILED, val_err.c_str());
                        }
                        u.server_identity = std::move(vrr.server_identity);
                        u.server_agent = std::move(vrr.server_agent);
                        if (vrr.status != stratum::capnp::RegisterStatus::ACCEPTED) {
                            SL_LOG_WARN("[SPLITTER] " << u.name() << " registration rejected: " << vrr.reject_reason);
                            return KJ_EXCEPTION(FAILED, "Upstream registration rejected");
                        }
                        u.extranonce1 = std::move(vrr.session_extranonce);
                        uint32_t magic = vrr.network_magic;
                        if (magic != m_config.magic) {
                            SL_LOG_ERROR("[SPLITTER] " << u.name() << " networkMagic mismatch! Expected 0x"
                                         << std::hex << m_config.magic << " but upstream returned 0x" << magic << std::dec
                                         << ". Rejecting upstream connection.");
                            return KJ_EXCEPTION(FAILED, "Upstream networkMagic mismatch");
                        }
                        SL_LOG_INFO("[SPLITTER] " << u.name() << " registered! "
                                    << (!u.server_identity.empty() ? ("serverIdentity=" + u.server_identity + " ") : "")
                                    << (!u.server_agent.empty() ? ("serverAgent=" + u.server_agent + " ") : "")
                                    << "networkMagic=0x" << std::hex << magic << " sessionExtranonce="
                                    << to_hex(u.extranonce1) << std::dec);
                    }
                    return kj::READY_NOW;
                });
        })
        .then([this, idx]() -> kj::Promise<void> {
            upstreamReadLoop(idx).detach([this, idx](kj::Exception&& e) {
                SL_LOG_WARN("[SPLITTER] " << m_upstreams[idx]->name() << " read loop terminated: " << e.getDescription().cStr());
                auto& u = *m_upstreams[idx];
                u.connected = false;
                u.stream = nullptr;
            });
            return kj::READY_NOW;
        })
        .catch_([this, idx](kj::Exception&& e) -> kj::Promise<void> {
            auto& u = *m_upstreams[idx];
            u.connected = false;
            u.stream = nullptr;
            SL_LOG_WARN("[SPLITTER] " << u.name() << " connection failed: " << e.getDescription().cStr() << ". Retrying in 2s...");

            if (!m_running.load()) return kj::READY_NOW;
            return m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this, idx]() {
                return connectUpstream(idx);
            });
        });
}

kj::Promise<void> HashrateSplitter::upstreamReadLoop(size_t idx) {
    if (!m_running.load() || idx >= m_upstreams.size() || m_upstreams[idx]->stream.get() == nullptr) {
        return kj::READY_NOW;
    }

    auto& u = *m_upstreams[idx];
    return readExact(*u.stream, u.len_buf, 4).then([this, idx]() -> kj::Promise<void> {
        auto& u = *m_upstreams[idx];
        uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(u.len_buf));
        if (length == 0 || length > MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
            return KJ_EXCEPTION(FAILED, "Invalid frame length from upstream");
        }

        auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
        auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());

        return readExact(*u.stream, bytes_ptr, length)
            .then([this, idx, words = kj::mv(words)]() mutable -> kj::Promise<void> {
                capnp::FlatArrayMessageReader reader(words);
                handleUpstreamMessage(idx, reader, words.asBytes());
                return upstreamReadLoop(idx);
            });
    });
}

void HashrateSplitter::handleUpstreamMessage(size_t idx, capnp::FlatArrayMessageReader& reader, kj::ArrayPtr<const uint8_t> /*raw_bytes*/) {
    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();

    if (msg.isMiningJob()) {
        auto job = msg.getMiningJob();
        std::string err;
        if (!MessageValidator::validateMiningJob(job, err)) {
            SL_LOG_ERROR("[SPLITTER] " << m_upstreams[idx]->name() << " sent invalid MiningJob: " << err);
            return;
        }
        auto& u = *m_upstreams[idx];
        m_downstream_server->setNetworkTarget(target_from_nbits(job.getNbits()));

        std::vector<uint8_t> downstream_head;
        if (job.hasScriptSigHead()) {
            auto ssh = job.getScriptSigHead();
            downstream_head.assign(ssh.begin(), ssh.end());
        }
        if (!u.extranonce1.empty()) {
            downstream_head.insert(downstream_head.end(), u.extranonce1.begin(), u.extranonce1.end());
        }

        ::capnp::MallocMessageBuilder out_msg;
        auto root = out_msg.initRoot<stratum::capnp::StratumMessage>();
        auto out_job = root.initMiningJob();
        out_job.setJobId(job.getJobId());
        out_job.setVersionRollingMask(job.getVersionRollingMask());
        out_job.setCoinbaseVersion(job.getCoinbaseVersion());
        out_job.setScriptSigHead(capnp::Data::Reader(downstream_head.data(), downstream_head.size()));
        if (job.hasScriptSigTail()) out_job.setScriptSigTail(job.getScriptSigTail());
        if (job.hasTemplateGraffiti()) out_job.setTemplateGraffiti(job.getTemplateGraffiti());
        out_job.setCoinbaseSequence(job.getCoinbaseSequence());
        out_job.setTemplateVoutCount(job.getTemplateVoutCount());
        if (job.hasTemplateVouts()) out_job.setTemplateVouts(job.getTemplateVouts());
        out_job.setCoinbaseLockTime(job.getCoinbaseLockTime());
        if (job.hasMerklePath()) out_job.setMerklePath(job.getMerklePath());
        out_job.setVersion(job.getVersion());
        if (job.hasPrevHash()) out_job.setPrevHash(job.getPrevHash());
        out_job.setNtime(job.getNtime());
        out_job.setNbits(job.getNbits());
        out_job.setHeight(job.getHeight());
        out_job.setTotalSats(job.getTotalSats());
        out_job.setUnallocatedSats(job.getUnallocatedSats());
        out_job.setTxCount(job.getTxCount());
        out_job.setCoinbaseWeightBudget(job.getCoinbaseWeightBudget());
        out_job.setGraffitiBudget(job.getGraffitiBudget());
        out_job.setScriptSigLen(job.getScriptSigLen());

        auto words = capnp::messageToFlatArray(out_msg);
        auto bytes = words.asBytes();
        if (bytes.size() > MAX_FRAME_SIZE) {
            SL_LOG_ERROR("[SPLITTER] Refusing to forward MiningJob: payload exceeds 16 KiB ceiling (" << bytes.size() << " bytes)");
            return;
        }
        u.current_job.assign(bytes.begin(), bytes.end());

        // Broadcast specifically to sessions mapped to this upstream
        m_downstream_server->broadcastToFilter(u.current_job, [this, idx](const ClientSession& s) {
            std::lock_guard<std::mutex> lock(m_routes_mutex);
            auto it = m_session_routes.find(s.session_id);
            return (it != m_session_routes.end() && it->second.upstream_idx == idx);
        });

    } else if (msg.isSetTarget()) {
        auto st = msg.getSetTarget();
        ValidatedSetTarget vst;
        std::string err;
        if (!MessageValidator::validateSetTarget(st, vst, err)) {
            SL_LOG_ERROR("[SPLITTER] " << m_upstreams[idx]->name() << " sent invalid SetTarget: " << err);
            return;
        }
        auto& u = *m_upstreams[idx];
        u.target = vst.target;

    } else if (msg.isShareResponse()) {
        auto sr = msg.getShareResponse();
        ValidatedShareResponse vsr;
        std::string err;
        MessageValidator::validateShareResponse(sr, vsr, err);
        uint8_t share_id = vsr.share_id;
        uint16_t key = (static_cast<uint16_t>(idx) << 8) | share_id;

        PendingShareReq req;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(m_pending_shares_mutex);
            auto it = m_pending_shares.find(key);
            if (it != m_pending_shares.end()) {
                req = std::move(it->second);
                m_pending_shares.erase(it);
                found = true;
            }
        }

        if (found && req.fulfiller.get() != nullptr) {
            StratumTcpServer::ShareResult res;
            res.status = vsr.status;
            res.block_found = vsr.block_found;
            res.reason = std::move(vsr.reason);
            if (res.status == stratum::capnp::ShareStatus::ACCEPTED) {
                m_downstream_server->recordAcceptedShare();
            } else {
                m_downstream_server->recordRejectedShare();
            }
            req.fulfiller->fulfill(std::move(res));
        }
    }
}

size_t HashrateSplitter::selectUpstream(const std::string& user_identity, uint64_t nominal_hashrate) {
    // 1. Worker Tag Matching
    for (size_t i = 0; i < m_upstreams.size(); ++i) {
        const auto& tag = m_upstreams[i]->config.tag;
        if (!tag.empty()) {
            // Check if identity ends with tag or contains tag
            if (user_identity.ends_with("." + tag) ||
                user_identity.ends_with("_" + tag) ||
                user_identity.find(tag) != std::string::npos) {
                if (m_upstreams[i]->connected || !m_config.allow_fallback) {
                    return i;
                }
            }
        }
    }

    // 2. Proportional Weight Matching across connected upstreams
    double total_weight = 0.0;
    uint64_t total_allocated = 0;
    std::vector<size_t> eligible;

    for (size_t i = 0; i < m_upstreams.size(); ++i) {
        if (m_upstreams[i]->connected && m_upstreams[i]->config.tag.empty()) {
            eligible.push_back(i);
            total_weight += m_upstreams[i]->config.weight;
            total_allocated += m_upstreams[i]->allocated_hashrate;
        }
    }

    // If no untagged upstreams connected, consider all connected
    if (eligible.empty()) {
        for (size_t i = 0; i < m_upstreams.size(); ++i) {
            if (m_upstreams[i]->connected) {
                eligible.push_back(i);
                total_weight += m_upstreams[i]->config.weight;
                total_allocated += m_upstreams[i]->allocated_hashrate;
            }
        }
    }

    if (eligible.empty()) {
        return 0; // Fallback to first upstream
    }

    if (total_weight <= 0.0) {
        total_weight = static_cast<double>(eligible.size());
    }

    // Pick upstream with highest target deficit: target_ratio - current_ratio
    size_t best_idx = eligible[0];
    double max_deficit = -std::numeric_limits<double>::infinity();

    double denom = static_cast<double>(total_allocated + (nominal_hashrate > 0 ? nominal_hashrate : 1));

    for (size_t idx : eligible) {
        double target_ratio = m_upstreams[idx]->config.weight / total_weight;
        double current_ratio = static_cast<double>(m_upstreams[idx]->allocated_hashrate) / denom;
        double deficit = target_ratio - current_ratio;
        if (deficit > max_deficit) {
            max_deficit = deficit;
            best_idx = idx;
        }
    }

    return best_idx;
}

void HashrateSplitter::onClientRegister(
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    std::string identity = req.getUserIdentity().cStr();
    uint64_t nominal = req.getNominalHashRate();

    std::lock_guard<std::mutex> lock(m_routes_mutex);
    size_t u_idx = selectUpstream(identity, nominal);
    auto& u = *m_upstreams[u_idx];

    if (u.target != std::array<uint8_t, 32>{}) {
        session->target = u.target;
    }

    u.allocated_hashrate += nominal;
    u.worker_count++;

    m_session_routes[session->session_id] = SessionRoute{u_idx, nominal};

    SL_LOG_INFO("[SPLITTER ROUTE] Client ID=" << session->session_id
                << " user=" << identity
                << " routed to Upstream[" << u_idx << "] ("
                << (u.config.tag.empty() ? "weight=" + std::to_string(u.config.weight) : "tag=" + u.config.tag)
                << ") workers_now=" << u.worker_count);
}

std::vector<uint8_t> HashrateSplitter::onClientGetJob(const ClientSession& session) {
    std::lock_guard<std::mutex> lock(m_routes_mutex);
    auto it = m_session_routes.find(session.session_id);
    if (it != m_session_routes.end()) {
        size_t u_idx = it->second.upstream_idx;
        if (u_idx < m_upstreams.size()) {
            return m_upstreams[u_idx]->current_job;
        }
    }
    return {};
}

void HashrateSplitter::onClientDisconnect(uint32_t session_id) {
    std::lock_guard<std::mutex> lock(m_routes_mutex);
    auto it = m_session_routes.find(session_id);
    if (it != m_session_routes.end()) {
        size_t u_idx = it->second.upstream_idx;
        if (u_idx < m_upstreams.size()) {
            auto& u = *m_upstreams[u_idx];
            if (u.allocated_hashrate >= it->second.nominal_hashrate) {
                u.allocated_hashrate -= it->second.nominal_hashrate;
            } else {
                u.allocated_hashrate = 0;
            }
            if (u.worker_count > 0) {
                u.worker_count--;
            }
            SL_LOG_INFO("[SPLITTER DISCONNECT] Client ID=" << session_id << " removed from Upstream[" << u_idx
                        << "] workers_remaining=" << u.worker_count);
        }
        m_session_routes.erase(it);
    }
}

kj::Promise<StratumTcpServer::ShareResult> HashrateSplitter::handleDownstreamShare(
    const stratum::capnp::SubmitShare::Reader& share,
    std::shared_ptr<ClientSession> session) {

    uint32_t sid = session ? session->session_id : 0;
    size_t u_idx = 0;
    {
        std::lock_guard<std::mutex> lock(m_routes_mutex);
        auto it = m_session_routes.find(sid);
        if (it != m_session_routes.end()) {
            u_idx = it->second.upstream_idx;
        } else {
            StratumTcpServer::ShareResult res;
            res.status = stratum::capnp::ShareStatus::STALE;
            res.reason = "x-unknown-session-route";
            return kj::Promise<StratumTcpServer::ShareResult>(res);
        }
    }

    if (u_idx >= m_upstreams.size() || !m_upstreams[u_idx]->connected || m_upstreams[u_idx]->stream.get() == nullptr) {
        StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::STALE;
        res.reason = "upstream-disconnected";
        return kj::Promise<StratumTcpServer::ShareResult>(res);
    }

    auto paf = kj::newPromiseAndFulfiller<StratumTcpServer::ShareResult>();

    uint8_t u_share_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_pending_shares_mutex);
        u_share_id = m_next_upstream_share_id++;
        uint16_t key = (static_cast<uint16_t>(u_idx) << 8) | u_share_id;
        m_pending_shares[key] = PendingShareReq{
            share.getShareId(),
            sid,
            kj::mv(paf.fulfiller)
        };
    }

    ::capnp::MallocMessageBuilder fwd_msg;
    auto root = fwd_msg.initRoot<stratum::capnp::StratumMessage>();
    auto fwd_share = root.initSubmitShare();
    fwd_share.setShareId(u_share_id);
    fwd_share.setJobId(share.getJobId());

    std::vector<uint8_t> full_miner_en;
    if (session && !session->extranonce1.empty()) {
        auto m_en = share.getMinerExtranonce();
        if (m_en.size() < session->extranonce1.size() ||
            std::memcmp(m_en.begin(), session->extranonce1.data(), session->extranonce1.size()) != 0) {
            full_miner_en.insert(full_miner_en.end(), session->extranonce1.begin(), session->extranonce1.end());
            full_miner_en.insert(full_miner_en.end(), m_en.begin(), m_en.end());
        } else {
            full_miner_en.assign(m_en.begin(), m_en.end());
        }
    } else {
        auto m_en = share.getMinerExtranonce();
        full_miner_en.assign(m_en.begin(), m_en.end());
    }

    // Upstream recombination: prepend upstream sessionExtranonce (u.extranonce1) which was appended to downstream scriptSigHead
    std::vector<uint8_t> fwd_miner_en;
    if (!m_upstreams[u_idx]->extranonce1.empty()) {
        fwd_miner_en.insert(fwd_miner_en.end(), m_upstreams[u_idx]->extranonce1.begin(), m_upstreams[u_idx]->extranonce1.end());
    }
    fwd_miner_en.insert(fwd_miner_en.end(), full_miner_en.begin(), full_miner_en.end());

    fwd_share.setNonce(share.getNonce());
    fwd_share.setNtime(share.getNtime());
    fwd_share.setVersion(share.getVersion());
    fwd_share.setMinerExtranonce(capnp::Data::Reader(fwd_miner_en.data(), fwd_miner_en.size()));
    fwd_share.setMinerGraffiti(share.getMinerGraffiti());
    if (share.hasMinerVouts()) {
        fwd_share.setMinerVouts(share.getMinerVouts());
        fwd_share.setMinerVoutCount(share.getMinerVoutCount());
    }

    writeFrame(*m_upstreams[u_idx]->stream, fwd_msg).detach([this, u_idx, u_share_id](kj::Exception&&) {
        std::lock_guard<std::mutex> lock(m_pending_shares_mutex);
        uint16_t key = (static_cast<uint16_t>(u_idx) << 8) | u_share_id;
        auto it = m_pending_shares.find(key);
        if (it != m_pending_shares.end()) {
            if (it->second.fulfiller.get() != nullptr) {
                StratumTcpServer::ShareResult res;
                res.status = stratum::capnp::ShareStatus::REJECTED;
                res.reason = "upstream-write-failed";
                it->second.fulfiller->fulfill(std::move(res));
            }
            m_pending_shares.erase(it);
        }
    });

    return kj::mv(paf.promise);
}

kj::Promise<void> HashrateSplitter::listenDownstream() {
    SL_LOG_INFO("[SPLITTER] Listening downstream on: " << m_config.listen_endpoint.to_string());

    return m_config.listen_endpoint.listen(m_context)
        .then([this](kj::Own<kj::ConnectionReceiver> receiver) {
            m_downstream_receiver = kj::mv(receiver);
            return acceptLoop(*m_downstream_receiver);
        });
}

kj::Promise<void> HashrateSplitter::acceptLoop(kj::ConnectionReceiver& receiver) {
    return receiver.accept().then([this, &receiver](kj::Own<kj::AsyncIoStream> client_stream) {
        m_downstream_server->acceptSession(kj::mv(client_stream)).detach([](kj::Exception&&) {});
        return acceptLoop(receiver);
    });
}

} // namespace stratum_local
