#include "stratum-local/stratum_pool.h"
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

StratumPool::StratumPool(kj::AsyncIoContext& context, PoolConfig config)
    : m_context(context),
      m_config(std::move(config)),
      m_ledger(m_config.pplns) {

    VardiffConfig vcfg = m_config.vardiff;
    if (m_config.vardiff_min_diff != 1.0) {
        vcfg.min_difficulty = m_config.vardiff_min_diff;
    }
    vcfg.initial_difficulty = std::max(vcfg.min_difficulty, vcfg.initial_difficulty);

    m_downstream_server = std::make_unique<StratumTcpServer>(m_config.listen_endpoint.port);
    m_downstream_server->setServerIdentity(m_config.server_identity);
    m_downstream_server->setServerAgent(m_config.server_agent);
    m_downstream_server->setTimer(&m_context.provider->getTimer());
    m_downstream_server->enablePeriodicMiningTicker();
    m_downstream_server->setVardiffEngine(std::make_shared<VardiffEngine>(vcfg));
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

    if (m_config.magic != 0) {
        m_downstream_server->setNetworkMagic(m_config.magic);
    }
}

StratumPool::~StratumPool() {
    stop();
}

void StratumPool::stop() {
    m_running.store(false);
    m_upstream_connected.store(false);
    m_upstream_stream = nullptr;
    m_downstream_receiver = nullptr;
}

kj::Promise<void> StratumPool::start() {
    connectUpstream().detach([](kj::Exception&&) {});
    return listenDownstream();
}

kj::Promise<void> StratumPool::connectUpstream() {
    if (!m_running.load()) return kj::READY_NOW;

    SL_LOG_INFO("[POOL] Connecting to upstream: " << m_config.upstream_endpoint.to_string());

    return m_config.upstream_endpoint.connect(m_context)
        .then([this](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            m_upstream_stream = kj::mv(stream);
            m_upstream_connected.store(true);
            SL_LOG_INFO("[POOL] Connected to upstream: " << m_config.upstream_endpoint.to_string());

            // Send RegisterRequest
            ::capnp::MallocMessageBuilder reg_msg;
            auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
            auto req = root.initRegisterRequest();
            req.setUserIdentity("stratum-pool");
            req.setNominalHashRate(m_config.nominal_hashrate);
            req.setUserAgent(m_config.user_agent);

            return writeFrame(*m_upstream_stream, reg_msg);
        })
        .then([this]() -> kj::Promise<void> {
            return readExact(*m_upstream_stream, m_len_buf, 4);
        })
        .then([this]() -> kj::Promise<void> {
            uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(m_len_buf));
            if (length == 0 || length > MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
                return KJ_EXCEPTION(FAILED, "Invalid frame length from upstream");
            }

            auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
            auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());

            return readExact(*m_upstream_stream, bytes_ptr, length)
                .then([this, words = kj::mv(words)]() mutable -> kj::Promise<void> {
                    capnp::FlatArrayMessageReader reader(words);
                    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
                    if (msg.isRegisterResponse()) {
                        auto resp = msg.getRegisterResponse();
                        ValidatedRegisterResponse vrr;
                        std::string val_err;
                        if (!MessageValidator::validateRegisterResponse(resp, vrr, val_err)) {
                            SL_LOG_ERROR("[POOL] Upstream invalid RegisterResponse: " << val_err);
                            return KJ_EXCEPTION(FAILED, val_err.c_str());
                        }
                        std::string server_identity = std::move(vrr.server_identity);
                        std::string server_agent = std::move(vrr.server_agent);
                        if (vrr.status != stratum::capnp::RegisterStatus::ACCEPTED) {
                            SL_LOG_WARN("[POOL] Upstream registration rejected: " << vrr.reject_reason);
                            return KJ_EXCEPTION(FAILED, "Upstream registration rejected");
                        }
                        m_extranonce1 = std::move(vrr.session_extranonce);
                        uint32_t magic = vrr.network_magic;
                        if (m_config.magic != 0 && magic != m_config.magic) {
                            SL_LOG_ERROR("[POOL] Upstream networkMagic mismatch! Expected 0x"
                                         << std::hex << m_config.magic << " but upstream returned 0x" << magic << std::dec);
                            return KJ_EXCEPTION(FAILED, "Upstream networkMagic mismatch");
                        }
                        if (m_downstream_server) {
                            m_downstream_server->setNetworkMagic(magic);
                            m_downstream_server->slicer().set_base(m_extranonce1, m_upstream_extranonce2_len);
                        }
                        SL_LOG_INFO("[POOL] Registered with upstream! "
                                    << (!server_identity.empty() ? ("serverIdentity=" + server_identity + " ") : "")
                                    << (!server_agent.empty() ? ("serverAgent=" + server_agent + " ") : "")
                                    << "networkMagic=0x" << std::hex << magic << std::dec
                                    << " sessionExtranonce len=" << m_extranonce1.size());
                    }
                    return kj::READY_NOW;
                });
        })
        .then([this]() -> kj::Promise<void> {
            upstreamReadLoop().detach([this](kj::Exception&& e) {
                SL_LOG_WARN("[POOL] Upstream read loop terminated: " << e.getDescription().cStr());
                m_upstream_connected.store(false);
                m_upstream_stream = nullptr;
            });
            return kj::READY_NOW;
        })
        .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
            m_upstream_connected.store(false);
            m_upstream_stream = nullptr;
            SL_LOG_WARN("[POOL] Upstream connection failed: " << e.getDescription().cStr() << ". Retrying in 2s...");

            if (!m_running.load()) return kj::READY_NOW;
            return m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this]() {
                return connectUpstream();
            });
        });
}

kj::Promise<void> StratumPool::upstreamReadLoop() {
    if (!m_running.load() || m_upstream_stream.get() == nullptr) {
        return kj::READY_NOW;
    }

    return readExact(*m_upstream_stream, m_len_buf, 4).then([this]() -> kj::Promise<void> {
        uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(m_len_buf));
        if (length == 0 || length > MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
            return KJ_EXCEPTION(FAILED, "Invalid frame length from upstream");
        }

        auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
        auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());

        return readExact(*m_upstream_stream, bytes_ptr, length)
            .then([this, words = kj::mv(words)]() mutable -> kj::Promise<void> {
                capnp::FlatArrayMessageReader reader(words);
                handleUpstreamMessage(reader);
                return upstreamReadLoop();
            });
    });
}

void StratumPool::handleUpstreamMessage(capnp::FlatArrayMessageReader& reader) {
    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();

    if (msg.isMiningJob()) {
        auto job = msg.getMiningJob();
        std::string err;
        if (!MessageValidator::validateMiningJob(job, err)) {
            m_rejected_upstream_jobs.fetch_add(1);
            SL_LOG_ERROR("[POOL] Rejecting invalid upstream MiningJob ID=" << job.getJobId() << ": " << err);
            return;
        }
        synthesizeAndBroadcastJob(job);

    } else if (msg.isSetTarget()) {
        auto st = msg.getSetTarget();
        ValidatedSetTarget vst;
        std::string err;
        if (!MessageValidator::validateSetTarget(st, vst, err)) {
            SL_LOG_ERROR("[POOL] Rejecting invalid upstream SetTarget: " << err);
            return;
        }
        std::lock_guard<std::mutex> lock(m_target_mutex);
        m_upstream_target = vst.target;
    }
}

void StratumPool::synthesizeAndBroadcastJob(const stratum::capnp::MiningJob::Reader& base_job) {
    std::vector<uint8_t> base_vouts;
    uint16_t base_vout_count = 0;
    uint64_t total_sats = base_job.getTotalSats();
    uint64_t unallocated_sats = base_job.getUnallocatedSats();

    if (unallocated_sats == 0 || unallocated_sats < m_ledger.config().dust_threshold_sats || unallocated_sats > total_sats) {
        m_rejected_upstream_jobs.fetch_add(1);
        SL_LOG_ERROR("[POOL] Rejecting upstream MiningJob ID=" << base_job.getJobId()
                     << ": insufficient or invalid unallocatedSats=" << unallocated_sats
                     << " (totalSats=" << total_sats << "; upstream allocated all funds)");
        return;
    }

    if (base_job.getNbits() != 0) {
        std::lock_guard<std::mutex> lock(m_target_mutex);
        m_network_target = target_from_nbits(base_job.getNbits());
        m_downstream_server->setNetworkTarget(m_network_target);
    }

    {
        std::lock_guard<std::mutex> lock(m_template_mutex);
        m_current_upstream_job_id = base_job.getJobId();
        auto tv = base_job.getTemplateVouts();
        base_vouts.assign(tv.begin(), tv.end());
        base_vout_count = base_job.getTemplateVoutCount();
        m_current_total_sats = total_sats;
        m_current_unallocated_sats = unallocated_sats;
    }

    uint16_t synthetic_vout_count = 0;
    uint64_t downstream_unallocated_sats = 0;
    auto synthetic_vouts = m_ledger.buildTemplateVouts(
        unallocated_sats, base_vouts, base_vout_count, synthetic_vout_count, downstream_unallocated_sats);

    size_t pool_vout_bytes = (synthetic_vouts.size() >= base_vouts.size())
        ? (synthetic_vouts.size() - base_vouts.size()) : 0;
    uint16_t pool_vout_count = (synthetic_vout_count >= base_vout_count)
        ? static_cast<uint16_t>(synthetic_vout_count - base_vout_count) : 0;

    {
        std::lock_guard<std::mutex> lock(m_template_mutex);
        m_current_unallocated_sats = downstream_unallocated_sats;
        m_current_pool_vouts.assign(
            synthetic_vouts.begin(),
            synthetic_vouts.begin() + static_cast<std::ptrdiff_t>(pool_vout_bytes));
        m_current_pool_vout_count = pool_vout_count;

        m_current_job_data.job_id = base_job.getJobId();
        m_current_job_data.version = base_job.getVersion();
        m_current_job_data.coinbase_version = base_job.getCoinbaseVersion();
        m_current_job_data.coinbase_sequence = base_job.getCoinbaseSequence();
        m_current_job_data.coinbase_lock_time = base_job.getCoinbaseLockTime();
        auto ph = base_job.getPrevHash();
        if (ph.size() == 32) {
            std::memcpy(m_current_job_data.prev_hash.data(), ph.begin(), 32);
        }
        m_current_job_data.nbits = base_job.getNbits();
        m_current_job_data.ntime = base_job.getNtime();
        m_current_job_data.height = base_job.getHeight();
        auto ssh = base_job.getScriptSigHead();
        m_current_job_data.script_sig_head.assign(ssh.begin(), ssh.end());
        auto sst = base_job.getScriptSigTail();
        m_current_job_data.script_sig_tail.assign(sst.begin(), sst.end());
        m_current_job_data.template_vouts = synthetic_vouts;
        m_current_job_data.template_vout_count = synthetic_vout_count;
        auto mp = base_job.getMerklePath();
        m_current_job_data.merkle_path.clear();
        for (size_t off = 0; off + 32 <= mp.size(); off += 32) {
            std::array<uint8_t, 32> h{};
            std::memcpy(h.data(), mp.begin() + off, 32);
            m_current_job_data.merkle_path.push_back(h);
        }
        auto tg = base_job.getTemplateGraffiti();
        m_current_job_data.template_graffiti.assign(tg.begin(), tg.end());
        m_current_job_data.graffiti_budget = base_job.getGraffitiBudget();
        m_current_job_data.script_sig_len = base_job.getScriptSigLen();
        m_has_current_job = true;
    }

    // Build synthesized MiningJob frame
    ::capnp::MallocMessageBuilder out_msg;
    auto root = out_msg.initRoot<stratum::capnp::StratumMessage>();
    auto out_job = root.initMiningJob();

    out_job.setJobId(base_job.getJobId());
    out_job.setVersionRollingMask(base_job.getVersionRollingMask());
    out_job.setCoinbaseVersion(base_job.getCoinbaseVersion());
    out_job.setCoinbaseSequence(base_job.getCoinbaseSequence());
    out_job.setCoinbaseLockTime(base_job.getCoinbaseLockTime());
    out_job.setScriptSigHead(base_job.getScriptSigHead());
    out_job.setScriptSigTail(base_job.getScriptSigTail());
    out_job.setTemplateGraffiti(base_job.getTemplateGraffiti());
    out_job.setTemplateVoutCount(synthetic_vout_count);
    out_job.setTemplateVouts(capnp::Data::Reader(synthetic_vouts.data(), synthetic_vouts.size()));
    out_job.setMerklePath(base_job.getMerklePath());
    out_job.setVersion(base_job.getVersion());
    out_job.setPrevHash(base_job.getPrevHash());
    out_job.setNtime(base_job.getNtime());
    out_job.setNbits(base_job.getNbits());
    out_job.setHeight(base_job.getHeight());
    out_job.setTotalSats(base_job.getTotalSats());
    out_job.setUnallocatedSats(downstream_unallocated_sats);
    out_job.setTxCount(base_job.getTxCount());

    // Deduct weight consumed by pool-injected outputs from coinbaseWeightBudget (BIP Section 2.5)
    size_t added_bytes = synthetic_vouts.size() > base_vouts.size() ? (synthetic_vouts.size() - base_vouts.size()) : 0;
    uint32_t consumed_wu = static_cast<uint32_t>(added_bytes * 4);
    uint32_t base_budget = base_job.getCoinbaseWeightBudget();
    uint32_t downstream_budget = (base_budget > consumed_wu) ? (base_budget - consumed_wu) : 0;
    out_job.setCoinbaseWeightBudget(downstream_budget);

    out_job.setTemplateVoutCount(synthetic_vout_count);
    out_job.setGraffitiBudget(base_job.getGraffitiBudget());
    out_job.setScriptSigLen(base_job.getScriptSigLen());

    auto words = capnp::messageToFlatArray(out_msg);
    auto bytes = words.asBytes();

    if (bytes.size() > MAX_FRAME_SIZE) {
        SL_LOG_ERROR("[POOL] Refusing to broadcast PPLNS job: payload exceeds 16 KiB ceiling (" << bytes.size() << " bytes)");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_template_mutex);
        m_latest_broadcast_job.assign(bytes.begin(), bytes.end());
    }

    m_downstream_server->setCurrentJob(m_latest_broadcast_job);
    m_downstream_server->queueBroadcast(m_latest_broadcast_job);
    m_downstream_server->processPendingBroadcasts();

    SL_LOG_INFO("[POOL] Broadcasted PPLNS job ID=" << base_job.getJobId()
                << " with " << synthetic_vout_count << " on-chain coinbase outputs (reward="
                << total_sats << " sats)");
}

void StratumPool::onClientRegister(
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    std::string identity = req.getUserIdentity().cStr();

    SL_LOG_INFO("[POOL CLIENT] Registered: ID=" << session->session_id
                << " identity=" << identity
                << " sessionExtranonce len=" << session->extranonce1.size());
}

std::vector<uint8_t> StratumPool::onClientGetJob(const ClientSession&) {
    std::lock_guard<std::mutex> lock(m_template_mutex);
    return m_latest_broadcast_job;
}

void StratumPool::onClientDisconnect(uint32_t session_id) {
    (void)session_id;
}

kj::Promise<StratumTcpServer::ShareResult> StratumPool::handleDownstreamShare(
    const stratum::capnp::SubmitShare::Reader& share,
    std::shared_ptr<ClientSession> session) {

    double diff = session ? (session->vardiff_state.current_difficulty > 0 ? session->vardiff_state.current_difficulty : 1.0) : 1.0;

    auto vouts_reader = share.getMinerVouts();
    std::span<const uint8_t> miner_vouts(
        reinterpret_cast<const uint8_t*>(vouts_reader.begin()),
        vouts_reader.size());
    uint16_t miner_vout_count = share.getMinerVoutCount();

    // Record share in PPLNS ledger directly from the miner's PoW-committed SubmitShare.minerVouts
    bool recorded = m_ledger.recordShareFromVouts(miner_vouts, miner_vout_count, diff);
    if (!recorded) {
        m_downstream_server->recordRejectedShare();
        StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::REJECTED;
        res.reason = "malformed-payout-output";
        return kj::Promise<StratumTcpServer::ShareResult>(res);
    }
    m_downstream_server->recordAcceptedShare(diff);

    // Check if the share also satisfies the upstream target (or block nbits target) and forward upstream
    bool block_found = false;
    if (m_upstream_connected.load() && m_upstream_stream.get() != nullptr) {
        MiningJobData job_snapshot;
        std::vector<uint8_t> pool_vouts;
        uint16_t pool_vout_count = 0;
        uint32_t upstream_job_id = 0;
        bool has_job = false;
        {
            std::lock_guard<std::mutex> lock(m_template_mutex);
            has_job = m_has_current_job && (share.getJobId() == m_current_upstream_job_id);
            if (has_job) {
                job_snapshot = m_current_job_data;
                pool_vouts = m_current_pool_vouts;
                pool_vout_count = m_current_pool_vout_count;
                upstream_job_id = m_current_upstream_job_id;
            }
        }

        if (has_job) {
            auto graf_reader = share.getMinerGraffiti();
            std::span<const uint8_t> miner_graffiti(
                reinterpret_cast<const uint8_t*>(graf_reader.begin()),
                graf_reader.size());

            auto en_reader = share.getMinerExtranonce();
            std::span<const uint8_t> miner_extranonce(
                reinterpret_cast<const uint8_t*>(en_reader.begin()),
                en_reader.size());

            auto cb_tx = assemble_legacy_coinbase(
                job_snapshot.coinbase_version,
                job_snapshot.script_sig_head,
                job_snapshot.script_sig_tail,
                miner_extranonce,
                job_snapshot.template_graffiti,
                miner_graffiti,
                miner_vouts,
                miner_vout_count,
                job_snapshot.template_vouts,
                job_snapshot.template_vout_count,
                job_snapshot.coinbase_sequence,
                job_snapshot.coinbase_lock_time);
            auto cb_txid = sha256d(cb_tx);
            auto merkle_root = fold_merkle_root(cb_txid, job_snapshot.merkle_path);
            uint32_t ver = share.getVersion() != 0 ? share.getVersion() : job_snapshot.version;
            uint32_t ntime = share.getNtime() != 0 ? share.getNtime() : job_snapshot.ntime;
            auto header = assemble_block_header(ver, job_snapshot.prev_hash, merkle_root, ntime, job_snapshot.nbits, share.getNonce());
            auto header_hash = sha256d(header);

            std::array<uint8_t, 32> up_target;
            std::array<uint8_t, 32> net_target;
            {
                std::lock_guard<std::mutex> lock(m_target_mutex);
                up_target = m_upstream_target;
                net_target = m_network_target;
            }

            block_found = check_target(header_hash, net_target);
            bool meets_upstream = block_found || check_target(header_hash, up_target);

            if (meets_upstream) {
                // Associative upstream submission: minerVouts_up = V_miner || V_pool
                std::vector<uint8_t> combined_miner_vouts;
                combined_miner_vouts.reserve(miner_vouts.size() + pool_vouts.size());
                combined_miner_vouts.insert(combined_miner_vouts.end(), miner_vouts.begin(), miner_vouts.end());
                combined_miner_vouts.insert(combined_miner_vouts.end(), pool_vouts.begin(), pool_vouts.end());
                uint16_t combined_vout_count = static_cast<uint16_t>(miner_vout_count + pool_vout_count);

                // Build forwarded minerExtranonce: ensure downstream suffix beyond m_extranonce1 is included
                std::vector<uint8_t> fwd_en;
                if (session && session->extranonce1.size() > m_extranonce1.size()) {
                    if (miner_extranonce.size() < session->extranonce1.size() ||
                        !std::equal(session->extranonce1.begin(), session->extranonce1.end(), miner_extranonce.begin())) {
                        fwd_en.insert(fwd_en.end(),
                                       session->extranonce1.begin() + static_cast<std::ptrdiff_t>(m_extranonce1.size()),
                                       session->extranonce1.end());
                    }
                }
                fwd_en.insert(fwd_en.end(), miner_extranonce.begin(), miner_extranonce.end());

                ::capnp::MallocMessageBuilder up_msg;
                auto root = up_msg.initRoot<stratum::capnp::StratumMessage>();
                auto up_sub = root.initSubmitShare();
                up_sub.setShareId(m_next_upstream_share_id.fetch_add(1));
                up_sub.setJobId(upstream_job_id);
                up_sub.setMinerExtranonce(capnp::Data::Reader(fwd_en.data(), fwd_en.size()));
                up_sub.setMinerGraffiti(graf_reader);
                up_sub.setNonce(share.getNonce());
                up_sub.setNtime(ntime);
                up_sub.setVersion(ver);
                up_sub.setMinerVoutCount(combined_vout_count);
                up_sub.setMinerVouts(capnp::Data::Reader(combined_miner_vouts.data(), combined_miner_vouts.size()));

                StratumTcpServer::ShareResult res;
                res.status = stratum::capnp::ShareStatus::ACCEPTED;
                res.reason = "";
                res.block_found = block_found;
                res.validated_diff = diff;

                return writeFrame(*m_upstream_stream, up_msg).then([res]() {
                    return res;
                });
            }
        }
    }

    StratumTcpServer::ShareResult res;
    res.status = stratum::capnp::ShareStatus::ACCEPTED;
    res.reason = "";
    res.block_found = block_found;
    res.validated_diff = diff;

    return kj::Promise<StratumTcpServer::ShareResult>(res);
}

kj::Promise<void> StratumPool::listenDownstream() {
    SL_LOG_INFO("[POOL] Listening for miners on: " << m_config.listen_endpoint.to_string());

    return m_config.listen_endpoint.listen(m_context)
        .then([this](kj::Own<kj::ConnectionReceiver> receiver) {
            m_downstream_receiver = kj::mv(receiver);
            return acceptLoop(*m_downstream_receiver);
        });
}

kj::Promise<void> StratumPool::acceptLoop(kj::ConnectionReceiver& receiver) {
    return receiver.accept().then([this, &receiver](kj::Own<kj::AsyncIoStream> client_stream) {
        m_downstream_server->acceptSession(kj::mv(client_stream)).detach([](kj::Exception&&) {});
        return acceptLoop(receiver);
    });
}

} // namespace stratum_local
