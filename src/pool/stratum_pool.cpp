#include "stratum-local/stratum_pool.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"
#include <cstring>
#include <algorithm>

namespace stratum_local {

StratumPool::StratumPool(kj::AsyncIoContext& context, PoolConfig config)
    : m_context(context),
      m_config(std::move(config)),
      m_ledger(m_config.pplns) {

    if (!m_config.state_file_path.empty()) {
        m_ledger.loadState(m_config.state_file_path);
    }

    VardiffConfig vcfg = m_config.vardiff;
    if (m_config.vardiff_min_diff != 1.0) {
        vcfg.min_difficulty = m_config.vardiff_min_diff;
    }
    vcfg.initial_difficulty = std::max(vcfg.min_difficulty, vcfg.initial_difficulty);

    m_downstream_server = std::make_unique<StratumTcpServer>(m_config.listen_endpoint.port);
    init_stratum_server(*m_downstream_server, {
        .server_identity = m_config.identity,
        .server_agent = m_config.server_agent,
        .magic = m_config.magic,
        .inactivity_timeout_seconds = m_config.inactivity_timeout_seconds,
        .vardiff = std::make_shared<VardiffEngine>(vcfg),
        .validator = nullptr,
        .max_hashrate = 0,
        .timer = &m_context.provider->getTimer(),
        .enable_mining_ticker = true,
        .init_default_slicer = false,
    });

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
}

StratumPool::~StratumPool() {
    stop();
}

void StratumPool::stop() {
    m_running.store(false);
    m_upstream_connected.store(false);
    if (!m_config.state_file_path.empty()) {
        m_ledger.saveState(m_config.state_file_path);
    } else if (!m_config.pplns.state_file_path.empty()) {
        m_ledger.saveState(m_config.pplns.state_file_path);
    }
    m_upstream_stream = nullptr;
    m_downstream_receiver = nullptr;
}

kj::Promise<void> StratumPool::start() {
    connectUpstream().detach([](kj::Exception&&) {});
    return listenDownstream();
}

kj::Promise<void> StratumPool::connectUpstream() {
    if (!m_running.load()) return kj::READY_NOW;

    SL_LOG_INFO("[UPSTREAM] Connecting: peer=" << m_config.upstream_endpoint.to_string());

    return m_config.upstream_endpoint.connect(m_context)
        .then([this](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            m_upstream_stream = kj::mv(stream);
            m_upstream_connected.store(true);

            UpstreamRegistrationConfig reg_cfg;
            reg_cfg.user_identity = !m_config.identity.empty() ? m_config.identity : "stratum-pool";
            reg_cfg.nominal_hashrate = m_config.nominal_hashrate;
            reg_cfg.user_agent = m_config.user_agent;
            reg_cfg.expected_magic = m_config.magic;

            return performUpstreamRegistration(
                       *m_upstream_stream, m_config.upstream_endpoint.to_string(), reg_cfg)
                .then([this](UpstreamSessionInfo info) {
                    m_upstream_identity = std::move(info.server_identity);
                    m_upstream_agent = std::move(info.server_agent);
                    m_session_extranonce = std::move(info.session_extranonce);
                    uint32_t magic = info.network_magic;
                    if (m_downstream_server) {
                        m_downstream_server->setNetworkMagic(magic);
                        m_downstream_server->slicer().set_base(m_session_extranonce, m_upstream_extranonce2_len);
                    }
                });
        })
        .then([this]() -> kj::Promise<void> {
            upstreamReadLoop().detach([this](kj::Exception&& e) {
                // Teardown cancels the pending read; that is not a failure.
                if (m_running.load()) {
                    SL_LOG_WARN("[UPSTREAM] " << upstream_name() << " disconnected: "
                                << e.getDescription().cStr());
                }
                m_upstream_connected.store(false);
                m_upstream_stream = nullptr;
            });
            return kj::READY_NOW;
        })
        .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
            m_upstream_connected.store(false);
            m_upstream_stream = nullptr;
            // Teardown cancels the pending connect; that is not a failure.
            if (!m_running.load()) return kj::READY_NOW;
            SL_LOG_WARN("[UPSTREAM] " << m_config.upstream_endpoint.to_string() << " connection failed: "
                        << e.getDescription().cStr() << ". Retrying in 2s...");

            return m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this]() {
                return connectUpstream();
            });
        });
}

kj::Promise<void> StratumPool::upstreamReadLoop() {
    if (!m_running.load() || m_upstream_stream.get() == nullptr) {
        return kj::READY_NOW;
    }

    return runFramedMessageLoop(*m_upstream_stream, upstream_name(), [this]() {
        return m_running.load() && m_upstream_stream.get() != nullptr;
    }, [this](const stratum::capnp::StratumMessage::Reader& msg) {
        handleUpstreamMessage(msg);
    });
}

void StratumPool::handleUpstreamMessage(const stratum::capnp::StratumMessage::Reader& msg) {
    if (msg.isMiningJob()) {
        synthesizeAndBroadcastJob(msg.getMiningJob());

    } else if (msg.isSetTarget()) {
        auto st = msg.getSetTarget();
        std::lock_guard<std::mutex> lock(m_target_mutex);
        std::memcpy(m_upstream_target.data(), st.getTarget().begin(), 32);
        SL_LOG_INFO("[UPSTREAM] " << upstream_name() << " set target: diff "
                    << format_difficulty(difficulty_from_target(m_upstream_target)));
    }
}

void StratumPool::synthesizeAndBroadcastJob(const stratum::capnp::MiningJob::Reader& base_job) {
    std::vector<uint8_t> base_vouts;
    uint16_t base_vout_count = 0;
    uint64_t total_sats = base_job.getTotalSats();
    uint64_t unallocated_sats = base_job.getUnallocatedSats();

    if (unallocated_sats == 0 || unallocated_sats < m_ledger.config().dust_threshold_sats || unallocated_sats > total_sats) {
        m_rejected_upstream_jobs.fetch_add(1);
        SL_LOG_ERROR("[JOB] Rejecting " << upstream_name() << " MiningJob ID=" << base_job.getJobId()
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
        m_current_job_data.version_rolling_mask = base_job.getVersionRollingMask();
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
        SL_LOG_ERROR("[JOB] Refusing to broadcast PPLNS job: payload exceeds 16 KiB ceiling (" << bytes.size() << " bytes)");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_template_mutex);
        m_latest_broadcast_job.assign(bytes.begin(), bytes.end());
    }

    m_downstream_server->setCurrentJob(m_latest_broadcast_job);
    m_downstream_server->queueBroadcast(m_latest_broadcast_job);
    m_downstream_server->processPendingBroadcasts();

    SL_LOG_INFO("[JOB] Broadcasting: id=" << base_job.getJobId()
                << " outputs=" << synthetic_vout_count
                << " reward=" << total_sats << " sats");
}

void StratumPool::onClientRegister(
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    // StratumTcpServer logs the shared [CLIENT REGISTER] line; the pool has no
    // extra per-client state to announce here.
    (void)session;
    (void)req;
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
    double active_pool_diff = m_downstream_server ? m_downstream_server->totalActiveDifficulty() : 0.0;
    bool recorded = m_ledger.recordShareFromVouts(miner_vouts, miner_vout_count, diff, active_pool_diff);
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

            uint32_t ver = share.getVersion() != 0 ? share.getVersion() : job_snapshot.version;
            uint32_t ntime = share.getNtime() != 0 ? share.getNtime() : job_snapshot.ntime;
            auto pow = evaluate_share_pow(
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
                job_snapshot.coinbase_lock_time,
                job_snapshot.merkle_path,
                ver,
                job_snapshot.prev_hash,
                ntime,
                job_snapshot.nbits,
                share.getNonce());
            auto header_hash = pow.header_hash;

            std::array<uint8_t, 32> up_target;
            std::array<uint8_t, 32> net_target;
            {
                std::lock_guard<std::mutex> lock(m_target_mutex);
                up_target = m_upstream_target;
                net_target = m_network_target;
            }

            block_found = check_target(header_hash, net_target);
            bool meets_upstream = block_found || check_target(header_hash, up_target);

            if (block_found) {
                std::array<uint8_t, 32> rev_hash = header_hash;
                std::reverse(rev_hash.begin(), rev_hash.end());
                std::string hash_hex = to_hex(rev_hash);

                std::string finder_addr;
                if (miner_vout_count > 0 && !miner_vouts.empty()) {
                    size_t offset = 0;
                    for (uint16_t i = 0; i < miner_vout_count; ++i) {
                        if (offset + 9 > miner_vouts.size()) break;
                        offset += 8;
                        uint64_t slen = 0;
                        uint8_t fb = miner_vouts[offset++];
                        if (fb < 0xfd) {
                            slen = fb;
                        } else if (fb == 0xfd && offset + 2 <= miner_vouts.size()) {
                            slen = miner_vouts[offset] | (miner_vouts[offset + 1] << 8);
                            offset += 2;
                        } else if (fb == 0xfe && offset + 4 <= miner_vouts.size()) {
                            slen = miner_vouts[offset] | (miner_vouts[offset + 1] << 8) |
                                  (miner_vouts[offset + 2] << 16) | (miner_vouts[offset + 3] << 24);
                            offset += 4;
                        } else {
                            break;
                        }
                        if (offset + slen > miner_vouts.size()) break;
                        auto start_it = miner_vouts.begin() + static_cast<std::ptrdiff_t>(offset);
                        auto end_it = start_it + static_cast<std::ptrdiff_t>(slen);
                        std::vector<uint8_t> sc(start_it, end_it);
                        offset += slen;
                        if (!sc.empty() && sc[0] != 0x6a) {
                            bool is_testnet = (m_config.magic != 0xD9B4BEF9);
                            char addr_buf[MAX_ADDRESS_STRING_LEN] = {0};
                            scriptpubkey_to_address(sc.data(), sc.size(), addr_buf, sizeof(addr_buf), is_testnet ? "tb" : "bc", is_testnet);
                            if (addr_buf[0] != '\0') {
                                finder_addr = addr_buf;
                            } else {
                                finder_addr = PplnsLedger::scriptToHex(sc);
                            }
                            break;
                        }
                    }
                }
                if (finder_addr.empty() && session) {
                    finder_addr = session->user_identity;
                }

                uint64_t reward_sats = job_snapshot.total_reward_sats > 0 ? job_snapshot.total_reward_sats : job_snapshot.total_sats;
                uint64_t pool_fee_sats = 0;
                if (m_config.pplns.pool_fee_percent > 0.0) {
                    pool_fee_sats = static_cast<uint64_t>(std::floor((static_cast<double>(reward_sats) * m_config.pplns.pool_fee_percent) / 100.0));
                }

                m_ledger.onBlockFound(job_snapshot.height, hash_hex, finder_addr, reward_sats, pool_fee_sats);
                SL_LOG_INFO("[WINNING BLOCK] Pool block found: height=" << job_snapshot.height
                            << " hash=" << hash_hex
                            << " finder=" << (finder_addr.empty() ? "unknown" : finder_addr)
                            << " reward=" << reward_sats << " sats");
            }

            if (meets_upstream) {
                // Associative upstream submission: minerVouts_up = V_miner || V_pool
                std::vector<uint8_t> combined_miner_vouts;
                combined_miner_vouts.reserve(miner_vouts.size() + pool_vouts.size());
                combined_miner_vouts.insert(combined_miner_vouts.end(), miner_vouts.begin(), miner_vouts.end());
                combined_miner_vouts.insert(combined_miner_vouts.end(), pool_vouts.begin(), pool_vouts.end());
                uint16_t combined_vout_count = static_cast<uint16_t>(miner_vout_count + pool_vout_count);

                // Build forwarded minerExtranonce: ensure downstream suffix beyond m_session_extranonce is included
                std::vector<uint8_t> fwd_en;
                if (session && session->session_extranonce.size() > m_session_extranonce.size()) {
                    if (miner_extranonce.size() < session->session_extranonce.size() ||
                        !std::equal(session->session_extranonce.begin(), session->session_extranonce.end(), miner_extranonce.begin())) {
                        fwd_en.insert(fwd_en.end(),
                                       session->session_extranonce.begin() + static_cast<std::ptrdiff_t>(m_session_extranonce.size()),
                                       session->session_extranonce.end());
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
    SL_LOG_INFO("[NET] Listening: peer=" << m_config.listen_endpoint.to_string()
                << " role=downstream miners");

    return m_config.listen_endpoint.listen(m_context)
        .then([this](kj::Own<kj::ConnectionReceiver> receiver) {
            m_downstream_receiver = kj::mv(receiver);
            return runServerAcceptLoop(*m_downstream_receiver, *m_downstream_server);
        });
}

} // namespace stratum_local
