#include "stratum-local/failover_arbiter.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"
#include <cstring>
#include <algorithm>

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

FailoverArbiter::FailoverArbiter(kj::AsyncIoContext& context, FailoverConfig config)
    : m_context(context),
      m_config(std::move(config)) {

    for (size_t i = 0; i < m_config.upstreams.size(); ++i) {
        auto u = std::make_unique<UpstreamState>();
        u->index = i;
        u->endpoint = m_config.upstreams[i];
        m_upstreams.push_back(std::move(u));
    }

    m_downstream_server = std::make_unique<StratumTcpServer>(m_config.listen_endpoint.port);
    m_downstream_server->setServerIdentity(m_config.server_identity);
    m_downstream_server->setServerAgent(m_config.server_agent);
    m_downstream_server->setTimer(&m_context.provider->getTimer());
    m_downstream_server->enablePeriodicMiningTicker();
    m_downstream_server->setVardiffEngine(std::make_shared<VardiffEngine>(m_config.vardiff));
    m_downstream_server->setInactivityTimeout(m_config.inactivity_timeout_seconds);
    m_downstream_server->setAsyncShareCallback([this](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<ClientSession> session) -> kj::Promise<StratumTcpServer::ShareResult> {
        return handleDownstreamShare(share, session);
    });

    m_downstream_server->setNetworkMagic(m_config.magic);
    m_downstream_server->slicer().set_base({}, 8, 1, 1);
}

FailoverArbiter::~FailoverArbiter() {
    stop();
}

void FailoverArbiter::stop() {
    m_running.store(false);
    for (auto& u : m_upstreams) {
        u->connected = false;
        u->stream = nullptr;
    }
    m_downstream_receiver = nullptr;
}

bool FailoverArbiter::isUpstreamConnected(size_t idx) const {
    if (idx < m_upstreams.size()) {
        return m_upstreams[idx]->connected;
    }
    return false;
}

kj::Promise<void> FailoverArbiter::start() {
    // 1. Start upstreams according to policy
    if (m_config.policy == FailoverPolicy::COLD_STANDBY) {
        if (!m_upstreams.empty()) {
            connectUpstream(0).detach([](kj::Exception&&) {});
        }
    } else {
        // HOT_STANDBY, RACE_TO_TIP, HIGHEST_REWARD connect all upstreams concurrently
        for (size_t i = 0; i < m_upstreams.size(); ++i) {
            connectUpstream(i).detach([](kj::Exception&&) {});
        }
    }

    // 2. Start downstream listener
    return listenDownstream();
}

kj::Promise<void> FailoverArbiter::connectUpstream(size_t idx) {
    if (!m_running.load() || idx >= m_upstreams.size()) {
        return kj::READY_NOW;
    }

    auto& u = *m_upstreams[idx];
    SL_LOG_INFO("[FAILOVER] Connecting to upstream[" << idx << "]: " << u.endpoint.to_string());

    return u.endpoint.connect(m_context)
        .then([this, idx](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            auto& u = *m_upstreams[idx];
            u.stream = kj::mv(stream);
            u.connected = true;
            u.has_upstream_target = false;
            u.upstream_target = target_from_difficulty(1.0);
            SL_LOG_INFO("[FAILOVER] Connected to upstream[" << idx << "]: " << u.endpoint.to_string());

            // Send RegisterRequest
            ::capnp::MallocMessageBuilder reg_msg;
            auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
            auto req = root.initRegisterRequest();
            req.setUserIdentity("stratum-failover");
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
                            SL_LOG_ERROR("[FAILOVER] " << u.name() << " invalid RegisterResponse: " << val_err);
                            return KJ_EXCEPTION(FAILED, val_err.c_str());
                        }
                        u.server_identity = std::move(vrr.server_identity);
                        u.server_agent = std::move(vrr.server_agent);
                        if (vrr.status != stratum::capnp::RegisterStatus::ACCEPTED) {
                            SL_LOG_WARN("[FAILOVER] " << u.name() << " registration rejected: " << vrr.reject_reason);
                            return KJ_EXCEPTION(FAILED, "Upstream registration rejected");
                        }
                        u.extranonce1 = std::move(vrr.session_extranonce);
                        uint32_t magic = vrr.network_magic;
                        if (magic != m_config.magic) {
                            SL_LOG_ERROR("[FAILOVER] " << u.name() << " networkMagic mismatch! Expected 0x"
                                         << std::hex << m_config.magic << " but upstream returned 0x" << magic << std::dec
                                         << ". Rejecting upstream connection.");
                            return KJ_EXCEPTION(FAILED, "Upstream networkMagic mismatch");
                        }
                        SL_LOG_INFO("[FAILOVER] " << u.name() << " registered! "
                                    << (!u.server_identity.empty() ? ("serverIdentity=" + u.server_identity + " ") : "")
                                    << (!u.server_agent.empty() ? ("serverAgent=" + u.server_agent + " ") : "")
                                    << "networkMagic=0x" << std::hex << magic
                                    << " sessionExtranonce=" << to_hex(u.extranonce1) << std::dec);
                    }
                    return kj::READY_NOW;
                });
        })
        .then([this, idx]() -> kj::Promise<void> {
            // Spawn continuous read loop for this upstream
            upstreamReadLoop(idx).detach([this, idx](kj::Exception&& e) {
                SL_LOG_WARN("[FAILOVER] " << m_upstreams[idx]->name() << " read loop terminated: "
                            << e.getDescription().cStr() << ". Reconnecting in 2s...");
                auto& u = *m_upstreams[idx];
                u.connected = false;
                u.stream = nullptr;
                evaluateFailoverOnDisconnect(idx);

                if (!m_running.load()) return;
                m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this, idx]() {
                    return connectUpstream(idx);
                }).detach([](kj::Exception&&) {});
            });
            return kj::READY_NOW;
        })
        .catch_([this, idx](kj::Exception&& e) -> kj::Promise<void> {
            auto& u = *m_upstreams[idx];
            u.connected = false;
            u.stream = nullptr;
            SL_LOG_WARN("[FAILOVER] " << u.name() << " connection failed: " << e.getDescription().cStr() << ". Retrying in 2s...");
            evaluateFailoverOnDisconnect(idx);

            if (!m_running.load()) return kj::READY_NOW;
            return m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this, idx]() {
                return connectUpstream(idx);
            });
        });
}

kj::Promise<void> FailoverArbiter::upstreamReadLoop(size_t idx) {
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
                handleUpstreamMessage(idx, reader);
                return upstreamReadLoop(idx);
            });
    });
}

void FailoverArbiter::handleUpstreamMessage(size_t idx, capnp::FlatArrayMessageReader& reader) {
    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();

    if (msg.isMiningJob()) {
        auto job = msg.getMiningJob();
        std::string err;
        if (!MessageValidator::validateMiningJob(job, err)) {
            SL_LOG_ERROR("[FAILOVER] " << m_upstreams[idx]->name() << " sent invalid MiningJob: " << err);
            return;
        }
        evaluateSwitchOnJob(idx, job);

    } else if (msg.isSetTarget()) {
        auto st = msg.getSetTarget();
        ValidatedSetTarget vst;
        std::string err;
        if (!MessageValidator::validateSetTarget(st, vst, err)) {
            SL_LOG_ERROR("[FAILOVER] " << m_upstreams[idx]->name() << " sent invalid SetTarget: " << err);
            return;
        }
        m_upstreams[idx]->upstream_target = vst.target;
        m_upstreams[idx]->has_upstream_target = true;
        SL_LOG_INFO("[FAILOVER] " << m_upstreams[idx]->name() << " set target: diff "
                    << format_difficulty(difficulty_from_target(m_upstreams[idx]->upstream_target)));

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

void FailoverArbiter::broadcastJob(size_t idx, const UpstreamState::CachedJob& job) {
    // Allocate downstream virtual job ID
    uint32_t virt_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_job_map_mutex);
        virt_id = m_next_virtual_job_id++;
        m_virtual_jobs[virt_id] = VirtualJobMapping{idx, job.job_id};
    }

    // Construct forwarded MiningJob with virtual jobId
    ::capnp::MallocMessageBuilder out_msg;
    auto root = out_msg.initRoot<stratum::capnp::StratumMessage>();
    auto out_job = root.initMiningJob();

    out_job.setJobId(virt_id);
    out_job.setVersionRollingMask(job.version_rolling_mask);
    out_job.setCoinbaseVersion(job.coinbase_version);
    std::vector<uint8_t> downstream_head = job.script_sig_head;
    const auto& u = *m_upstreams[idx];
    if (!u.extranonce1.empty()) {
        downstream_head.insert(downstream_head.end(), u.extranonce1.begin(), u.extranonce1.end());
    }
    out_job.setScriptSigHead(capnp::Data::Reader(downstream_head.data(), downstream_head.size()));
    out_job.setScriptSigTail(capnp::Data::Reader(job.script_sig_tail.data(), job.script_sig_tail.size()));
    out_job.setTemplateGraffiti(capnp::Data::Reader(job.template_graffiti.data(), job.template_graffiti.size()));

    out_job.setCoinbaseSequence(job.coinbase_sequence);
    out_job.setTemplateVoutCount(job.template_vout_count);
    out_job.setTemplateVouts(capnp::Data::Reader(job.template_vouts.data(), job.template_vouts.size()));
    out_job.setCoinbaseLockTime(job.coinbase_lock_time);
    out_job.setScriptSigTail(capnp::Data::Reader(job.script_sig_tail.data(), job.script_sig_tail.size()));
    out_job.setMerklePath(capnp::Data::Reader(job.merkle_path.data(), job.merkle_path.size()));
    out_job.setVersion(job.version);
    out_job.setPrevHash(capnp::Data::Reader(job.prev_hash.data(), job.prev_hash.size()));
    out_job.setNtime(job.ntime);
    out_job.setNbits(job.nbits);
    out_job.setHeight(job.height);
    out_job.setTotalSats(job.total_sats);
    out_job.setUnallocatedSats(job.unallocated_sats);
    out_job.setTxCount(job.tx_count);
    out_job.setCoinbaseWeightBudget(job.coinbase_weight_budget);
    out_job.setTemplateVoutCount(job.template_vout_count);
    out_job.setGraffitiBudget(job.graffiti_budget);
    out_job.setScriptSigLen(job.script_sig_len);

    auto words = capnp::messageToFlatArray(out_msg);
    auto bytes = words.asBytes();
    if (bytes.size() > MAX_FRAME_SIZE) {
        SL_LOG_ERROR("[FAILOVER] Refusing to broadcast MiningJob: payload exceeds 16 KiB ceiling (" << bytes.size() << " bytes)");
        return;
    }
    std::vector<uint8_t> out_bytes(bytes.begin(), bytes.end());

    m_downstream_server->setCurrentJob(out_bytes);
    m_downstream_server->queueBroadcast(out_bytes);
    m_downstream_server->processPendingBroadcasts();
}

void FailoverArbiter::evaluateSwitchOnJob(
    size_t idx,
    const stratum::capnp::MiningJob::Reader& job) {

    auto& u = *m_upstreams[idx];
    u.has_job = true;
    u.cached_job.job_id = job.getJobId();
    u.cached_job.version_rolling_mask = job.getVersionRollingMask();
    u.cached_job.coinbase_version = job.getCoinbaseVersion();
    auto ssh = job.getScriptSigHead();
    u.cached_job.script_sig_head.assign(ssh.begin(), ssh.end());
    auto sst = job.getScriptSigTail();
    u.cached_job.script_sig_tail.assign(sst.begin(), sst.end());
    auto tg = job.getTemplateGraffiti();
    u.cached_job.template_graffiti.assign(tg.begin(), tg.end());
    u.cached_job.coinbase_sequence = job.getCoinbaseSequence();
    auto tv = job.getTemplateVouts();
    u.cached_job.template_vouts.assign(tv.begin(), tv.end());
    u.cached_job.template_vout_count = job.getTemplateVoutCount();
    u.cached_job.coinbase_lock_time = job.getCoinbaseLockTime();
    auto mp = job.getMerklePath();
    u.cached_job.merkle_path.assign(mp.begin(), mp.end());
    u.cached_job.version = job.getVersion();
    auto ph = job.getPrevHash();
    if (ph.size() == 32) {
        std::memcpy(u.cached_job.prev_hash.data(), ph.begin(), 32);
        std::memcpy(u.last_prev_hash.data(), ph.begin(), 32);
    }
    u.cached_job.ntime = job.getNtime();
    u.cached_job.nbits = job.getNbits();
    u.cached_job.height = job.getHeight();
    u.last_height = job.getHeight();
    u.cached_job.total_sats = job.getTotalSats();
    u.last_reward_sats = job.getTotalSats();
    u.cached_job.unallocated_sats = job.getUnallocatedSats();
    u.cached_job.tx_count = job.getTxCount();
    u.cached_job.coinbase_weight_budget = job.getCoinbaseWeightBudget();
    u.cached_job.template_vout_count = job.getTemplateVoutCount();
    u.cached_job.graffiti_budget = job.getGraffitiBudget();
    u.cached_job.script_sig_len = job.getScriptSigLen();
    u.last_real_job_id = job.getJobId();

    bool should_switch = false;
    size_t current_active = m_active_upstream_idx.load();

    if (m_config.policy == FailoverPolicy::HOT_STANDBY || m_config.policy == FailoverPolicy::COLD_STANDBY) {
        if (idx == current_active) {
            should_switch = true;
        } else if (!m_upstreams[current_active]->connected) {
            bool is_highest_connected = true;
            for (size_t i = 0; i < idx; ++i) {
                if (m_upstreams[i]->connected) {
                    is_highest_connected = false;
                    break;
                }
            }
            if (is_highest_connected) {
                should_switch = true;
            }
        } else if (idx < current_active) {
            // Higher priority upstream reconnected and is sending a job
            should_switch = true;
        }
    } else if (m_config.policy == FailoverPolicy::RACE_TO_TIP) {
        // If prevHash differs from currently active prevHash, this upstream has a new tip!
        if (u.last_prev_hash != m_active_prev_hash) {
            should_switch = true;
            SL_LOG_INFO("[FAILOVER RACE] " << u.name() << " won tip race! height=" << u.last_height);
        } else if (idx == current_active) {
            should_switch = true;
        } else if (!m_upstreams[current_active]->connected) {
            should_switch = true;
        }
    } else if (m_config.policy == FailoverPolicy::HIGHEST_REWARD) {
        if (u.last_prev_hash != m_active_prev_hash) {
            // Tip changed: immediately follow the new tip
            should_switch = true;
            SL_LOG_INFO("[FAILOVER REWARD] " << u.name() << " new tip! height=" << u.last_height);
        } else if (!m_upstreams[current_active]->connected) {
            should_switch = true;
        } else if (u.last_reward_sats > m_active_reward_sats || idx == current_active) {
            // Same tip, but higher fees/reward!
            should_switch = true;
            SL_LOG_INFO("[FAILOVER REWARD] " << u.name() << " optimal reward=" << u.last_reward_sats << " sats");
        }
    }

    if (should_switch) {
        if (idx != current_active) {
            SL_LOG_INFO("[FAILOVER] Switched active upstream to " << m_upstreams[idx]->name() << ": " << m_upstreams[idx]->endpoint.to_string());
        }
        m_active_upstream_idx.store(idx);
        m_active_prev_hash = u.last_prev_hash;
        m_active_reward_sats = u.last_reward_sats;

        m_downstream_server->setNetworkTarget(target_from_nbits(u.cached_job.nbits));
        broadcastJob(idx, u.cached_job);
    }
}

void FailoverArbiter::evaluateFailoverOnDisconnect(size_t failed_idx) {
    if (failed_idx != m_active_upstream_idx.load()) {
        return;
    }

    SL_LOG_WARN("[FAILOVER] Active upstream[" << failed_idx << "] disconnected! Searching for healthy failover...");

    // Find next connected upstream in priority order
    for (size_t i = 0; i < m_upstreams.size(); ++i) {
        if (i != failed_idx && m_upstreams[i]->connected) {
            m_active_upstream_idx.store(i);
            m_active_prev_hash = m_upstreams[i]->last_prev_hash;
            m_active_reward_sats = m_upstreams[i]->last_reward_sats;
            SL_LOG_INFO("[FAILOVER] Switched active upstream to[" << i << "]: " << m_upstreams[i]->endpoint.to_string());

            if (m_upstreams[i]->has_job) {
                broadcastJob(i, m_upstreams[i]->cached_job);
            }
            return;
        }
    }

    if (m_config.policy == FailoverPolicy::COLD_STANDBY) {
        // Cold standby: attempt to connect to next upstream
        size_t next_idx = (failed_idx + 1) % m_upstreams.size();
        SL_LOG_INFO("[FAILOVER] Cold failover: activating upstream[" << next_idx << "]");
        connectUpstream(next_idx).detach([](kj::Exception&&) {});
    }
}

kj::Promise<void> FailoverArbiter::listenDownstream() {
    SL_LOG_INFO("[FAILOVER] Listening downstream on: " << m_config.listen_endpoint.to_string());

    return m_config.listen_endpoint.listen(m_context)
        .then([this](kj::Own<kj::ConnectionReceiver> receiver) {
            m_downstream_receiver = kj::mv(receiver);
            return acceptLoop(*m_downstream_receiver);
        });
}

kj::Promise<void> FailoverArbiter::acceptLoop(kj::ConnectionReceiver& receiver) {
    return receiver.accept().then([this, &receiver](kj::Own<kj::AsyncIoStream> client_stream) {
        m_downstream_server->acceptSession(kj::mv(client_stream)).detach([](kj::Exception&&) {});
        return acceptLoop(receiver);
    });
}

kj::Promise<StratumTcpServer::ShareResult> FailoverArbiter::handleDownstreamShare(
    const stratum::capnp::SubmitShare::Reader& share,
    std::shared_ptr<ClientSession> session) {

    uint32_t virt_job_id = share.getJobId();
    VirtualJobMapping map;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(m_job_map_mutex);
        auto it = m_virtual_jobs.find(virt_job_id);
        if (it != m_virtual_jobs.end()) {
            map = it->second;
            found = true;
        }
    }

    if (!found) {
        StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::STALE;
        res.reason = "stale-job";
        return kj::Promise<StratumTcpServer::ShareResult>(res);
    }

    size_t u_idx = map.upstream_idx;
    if (u_idx >= m_upstreams.size() || !m_upstreams[u_idx]->connected || m_upstreams[u_idx]->stream.get() == nullptr) {
        StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::STALE;
        res.reason = "upstream-disconnected";
        return kj::Promise<StratumTcpServer::ShareResult>(res);
    }

    auto& u = *m_upstreams[u_idx];
    if (!u.has_job) {
        StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::STALE;
        res.reason = "x-no-upstream-job";
        return kj::Promise<StratumTcpServer::ShareResult>(res);
    }

    const auto& job = u.cached_job;

    // 1. Reconstruct candidate coinbase and block header to evaluate Proof-of-Work
    auto graf_reader = share.getMinerGraffiti();
    std::span<const uint8_t> miner_graffiti(
        reinterpret_cast<const uint8_t*>(graf_reader.begin()),
        graf_reader.size());

    auto vouts_reader = share.getMinerVouts();
    std::span<const uint8_t> miner_vouts(
        reinterpret_cast<const uint8_t*>(vouts_reader.begin()),
        vouts_reader.size());
    uint16_t miner_vout_count = share.getMinerVoutCount();

    // 0. Validate Miner Payout Outputs (Standard Script & Dust Enforcement with Ingress Caching)
    uint64_t unallocated_sats = job.unallocated_sats;
    uint64_t miner_total_sats = 0;
    bool payout_cached = false;

    std::array<uint8_t, 32> current_payout_hash{};
    if (session) {
        current_payout_hash = sha256(miner_vouts);
        if (session->has_payout_hash && session->last_payout_count == miner_vout_count && session->last_payout_hash == current_payout_hash) {
            miner_total_sats = session->last_payout_total_sats;
            if (miner_total_sats <= unallocated_sats) {
                payout_cached = true;
            }
        }
    }

    if (!payout_cached) {
        std::string err_reason;
        std::string err_detail;
        if (!validate_miner_vouts(miner_vouts, miner_vout_count, unallocated_sats,
                                 /*allow_unallocated=*/true, m_config.allow_non_standard_payouts,
                                 miner_total_sats, err_reason, err_detail)) {
            StratumTcpServer::ShareResult res;
            res.status = stratum::capnp::ShareStatus::REJECTED;
            res.reason = err_reason;
            res.block_found = false;
            return kj::Promise<StratumTcpServer::ShareResult>(res);
        }
        if (session) {
            session->last_payout_hash = current_payout_hash;
            session->last_payout_count = miner_vout_count;
            session->last_payout_total_sats = miner_total_sats;
            session->has_payout_hash = true;
        }
    }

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

    std::vector<uint8_t> downstream_head = job.script_sig_head;
    if (!u.extranonce1.empty()) {
        downstream_head.insert(downstream_head.end(), u.extranonce1.begin(), u.extranonce1.end());
    }

    auto cb_tx = assemble_legacy_coinbase(
        job.coinbase_version,
        downstream_head,
        job.script_sig_tail,
        full_miner_en,
        job.template_graffiti,
        miner_graffiti,
        miner_vouts,
        miner_vout_count,
        job.template_vouts,
        job.template_vout_count,
        job.coinbase_sequence,
        job.coinbase_lock_time);
    auto cb_txid = sha256d(cb_tx);

    std::vector<std::array<uint8_t, 32>> merkle_branches;
    for (size_t off = 0; off + 32 <= job.merkle_path.size(); off += 32) {
        std::array<uint8_t, 32> h{};
        std::memcpy(h.data(), job.merkle_path.data() + off, 32);
        merkle_branches.push_back(h);
    }
    auto merkle_root = fold_merkle_root(cb_txid, merkle_branches);

    uint32_t ver = share.getVersion() != 0 ? share.getVersion() : job.version;
    uint32_t ntime = share.getNtime() != 0 ? share.getNtime() : job.ntime;
    auto header = assemble_block_header(ver, job.prev_hash, merkle_root, ntime, job.nbits, share.getNonce());
    auto header_hash = sha256d(header);

    auto net_target = target_from_nbits(job.nbits);
    bool block_found = check_target(header_hash, net_target);

    // Filter against upstream target:
    // If upstream target is active and share does not meet upstream target, absorb locally!
    bool meets_upstream = block_found || (u.has_upstream_target ? check_target(header_hash, u.upstream_target) : true);
    if (!meets_upstream) {
        // Sub-upstream share: satisfies downstream worker target, but not upstream target.
        // Acknowledge locally as ACCEPTED without forwarding to upstream.
        StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::ACCEPTED;
        res.reason = "";
        res.block_found = false;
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
            session ? session->session_id : 0,
            kj::mv(paf.fulfiller)
        };
    }

    // Construct forwarded SubmitShare with real_job_id and u_share_id
    // Upstream recombination: prepend upstream sessionExtranonce (u.extranonce1) which was appended to downstream scriptSigHead
    std::vector<uint8_t> fwd_miner_en;
    if (!m_upstreams[u_idx]->extranonce1.empty()) {
        fwd_miner_en.insert(fwd_miner_en.end(), m_upstreams[u_idx]->extranonce1.begin(), m_upstreams[u_idx]->extranonce1.end());
    }
    fwd_miner_en.insert(fwd_miner_en.end(), full_miner_en.begin(), full_miner_en.end());

    ::capnp::MallocMessageBuilder fwd_msg;
    auto root = fwd_msg.initRoot<stratum::capnp::StratumMessage>();
    auto fwd_share = root.initSubmitShare();
    fwd_share.setShareId(u_share_id);
    fwd_share.setJobId(map.real_job_id);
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
        // On write failure, fulfill with error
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

} // namespace stratum_local
