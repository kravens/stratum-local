#include "stratum-local/sv1/sv1_upstream.h"
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace stratum_local {

namespace {

constexpr size_t kMaxPoolReadBufferBytes = 262144;

} // anonymous namespace

Sv1UpstreamBridge::Sv1UpstreamBridge(
    kj::AsyncIoContext& context,
    Sv1UpstreamConfig config)
    : m_context(context),
      m_config(std::move(config)),
      m_next_req_id(100),
      m_tasks(m_task_error_handler) {
    m_version_rolling_mask = m_config.version_rolling_mask;

    m_pool_conn = std::make_unique<UpstreamConnection>(
        m_context,
        m_config.effective_upstream_endpoint(),
        UpstreamConnection::Callbacks{
            .display_name = [this]() { return m_config.effective_upstream_endpoint().to_string(); },
            .on_connect = [this](kj::AsyncIoStream&) { return onPoolConnect(); },
            .read_loop = [this](kj::AsyncIoStream& stream) { return poolReadLoop(stream); },
            .on_disconnect = [this](bool was_connected) { onPoolDisconnect(was_connected); },
        });
}

Sv1UpstreamBridge::~Sv1UpstreamBridge() {
    stop();
}

void Sv1UpstreamBridge::stop() {
    if (!m_running.exchange(false)) {
        return;
    }
    if (m_tcp_server) {
        m_tcp_server->disablePeriodicMiningTicker();
    }
    m_tasks.clear();
    if (m_pool_conn) {
        m_pool_conn->stop();
    }
}

void Sv1UpstreamBridge::onPoolDisconnect(bool was_connected) {
    (void)was_connected;
    m_read_buf.clear();
    m_version_rolling_negotiated = false;
    m_version_rolling_mask = m_config.version_rolling_mask;
    m_suggested_this_session = false;
    m_tcp_server->setInitialTargetForZeroNominal(false);

    // The next pool session starts at its own default difficulty and announces
    // it with set_difficulty. Until then the old pool's floor and job ids are
    // stale, and keeping them forwards shares at a difficulty nobody enforces.
    if (auto engine = m_tcp_server->getVardiffEngine()) {
        auto cfg = engine->getConfig();
        cfg.min_difficulty = m_config.vardiff.min_difficulty;
        engine->setConfig(cfg);
    }
    {
        std::lock_guard<std::mutex> lock(m_jobs_mutex);
        m_job_ids.clear();
        m_pool_job_ids.clear();
        m_job_order.clear();
    }

    std::vector<PendingSubmit> orphaned;
    {
        std::lock_guard<std::mutex> lock(m_submits_mutex);
        orphaned.reserve(m_pending_submits.size());
        for (auto& [req_id, ps] : m_pending_submits) {
            (void)req_id;
            orphaned.push_back(std::move(ps));
        }
        m_pending_submits.clear();
    }

    for (auto& ps : orphaned) {
        if (ps.fulfiller) {
            StratumTcpServer::ShareResult sr;
            sr.status = stratum::capnp::ShareStatus::STALE;
            sr.reason = "upstream-disconnected";
            if (m_tcp_server) {
                m_tcp_server->recordRejectedShare();
            }
            ps.fulfiller->fulfill(std::move(sr));
        }
    }
}

kj::Promise<void> Sv1UpstreamBridge::start() {
    auto listen_ep = m_config.listen_endpoint;
    m_tcp_server = std::make_unique<StratumTcpServer>(listen_ep.port);
    init_stratum_server(*m_tcp_server, {
        .server_identity = m_config.identity,
        .server_agent = m_config.server_agent,
        .vardiff = std::make_shared<VardiffEngine>(m_config.vardiff),
        .timer = &m_context.provider->getTimer(),
        .enable_mining_ticker = true,
        .init_default_slicer = false,
    });

    m_tcp_server->setAsyncShareCallback(
        [this](const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<ClientSession> session) {
            return handleDownstreamShare(share, session);
        });

    m_tcp_server->setRegisterCallback(
        [this](std::shared_ptr<ClientSession> session, const stratum::capnp::RegisterRequest::Reader& req) {
            if (!session) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(m_clients_mutex);
                m_client_hashrates[session->session_id] = req.getNominalHashRate();
            }
            suggest_pool_difficulty();
        });

    m_tcp_server->setDisconnectCallback(
        [this](uint32_t session_id) {
            {
                std::lock_guard<std::mutex> lock(m_clients_mutex);
                m_client_hashrates.erase(session_id);
            }
            suggest_pool_difficulty();
        });

    // Start listening downstream (managed by m_tasks) and connect to upstream pool
    return listen_ep.listen(m_context)
        .then([this, listen_ep](kj::Own<kj::ConnectionReceiver> receiver) {
            auto receiver_ptr = receiver.get();
            SL_LOG_INFO("[NET] Listening: peer=" << listen_ep.to_string()
                        << " role=downstream proto=stratum-local");
            m_tasks.add(runServerAcceptLoop(*receiver_ptr, *m_tcp_server, &m_tasks).attach(kj::mv(receiver)));
            m_pool_conn->start();
        });
}

kj::Promise<void> Sv1UpstreamBridge::onPoolConnect() {
    m_read_buf.clear();
    m_version_rolling_negotiated = false;
    m_version_rolling_mask = m_config.version_rolling_mask;
    m_suggested_this_session = false;
    SL_LOG_INFO("[UPSTREAM] Connected: peer=" << m_config.effective_upstream_endpoint().to_string());

    // Send mining.subscribe
    std::string sub_req = Sv1Protocol::format_subscribe_request(1, "sl-sv1-upstream/0.1.0");
    return m_pool_conn->writeText(sub_req);
}

kj::Promise<void> Sv1UpstreamBridge::poolReadLoop(kj::AsyncIoStream& stream) {
    if (!m_running.load() || !m_pool_conn || !m_pool_conn->isStreamOpen()) {
        return kj::READY_NOW;
    }

    auto buffer = kj::heapArray<uint8_t>(1024);
    auto slice = buffer.asPtr();

    return stream.read(slice.begin(), 1, slice.size())
        .then([this, &stream, buffer = kj::mv(buffer)](size_t amount) mutable -> kj::Promise<void> {
            if (amount == 0) {
                return KJ_EXCEPTION(DISCONNECTED, "Pool stream closed by remote");
            }

            m_read_buf.append(reinterpret_cast<const char*>(buffer.begin()), amount);

            size_t newline_pos = std::string::npos;
            while ((newline_pos = m_read_buf.find('\n')) != std::string::npos) {
                std::string line = m_read_buf.substr(0, newline_pos);
                m_read_buf.erase(0, newline_pos + 1);

                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (!line.empty()) {
                    processPoolLine(std::move(line));
                }
            }

            if (m_read_buf.size() > kMaxPoolReadBufferBytes) {
                return KJ_EXCEPTION(FAILED, "Upstream SV1 pool exceeded maximum line length");
            }

            return poolReadLoop(stream);
        });
}

void Sv1UpstreamBridge::processPoolLine(std::string line) {
    Sv1Message msg;
    if (!Sv1Protocol::parse_line(line, msg)) {
        return;
    }

    if (msg.is_response) {
        if (msg.id == 1) {
            // Subscribe response
            Sv1SubscribeResult res;
            if (Sv1Protocol::parse_subscribe_response(msg, res)) {
                m_extranonce1 = res.extranonce1;
                m_extranonce2_size = res.extranonce2_size;
                SL_LOG_INFO("[UPSTREAM] Pool subscribe accepted: extranonce1="
                            << to_hex(m_extranonce1) << " extranonce2_size="
                            << static_cast<int>(m_extranonce2_size));

                // Send authorize
                std::string auth_req = Sv1Protocol::format_authorize_request(2, m_config.user, m_config.pass);
                m_pool_conn->enqueueText(auth_req);
            }
        } else if (msg.id == 2) {
            SL_LOG_INFO("[UPSTREAM] Authorized on pool as " << m_config.user);

            // BIP 310 version rolling negotiation. Pools that do not implement it
            // simply reply with an error or a result without a mask.
            m_pool_conn->enqueueText(Sv1Protocol::format_configure_request(3, m_version_rolling_mask));

        } else if (msg.id == 3) {
            uint32_t mask = 0;
            uint32_t negotiated = 0;
            if (Sv1Protocol::parse_configure_response(msg, mask)) {
                // BIP 310 returns server_mask & miner_mask. Intersect with the
                // configured request so a wider or malformed pool mask cannot
                // grant downstream miners bits (such as the BIP 9 top tag)
                // that the bridge never offered.
                negotiated = mask & m_config.version_rolling_mask;
            }
            if (negotiated != 0) {
                m_version_rolling_mask = negotiated;
                m_version_rolling_negotiated = true;
                SL_LOG_INFO("[UPSTREAM] Pool version rolling mask: 0x"
                            << std::hex << negotiated << std::dec);
            } else {
                m_version_rolling_negotiated = false;
                SL_LOG_DEBUG("[UPSTREAM] Pool did not negotiate version rolling; using configured mask 0x"
                             << std::hex << m_version_rolling_mask << std::dec);
            }

        } else if (msg.id >= 100) {
            // Submit response
            uint64_t req_id = static_cast<uint64_t>(msg.id);
            PendingSubmit ps;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(m_submits_mutex);
                auto it = m_pending_submits.find(req_id);
                if (it != m_pending_submits.end()) {
                    ps = std::move(it->second);
                    m_pending_submits.erase(it);
                    found = true;
                }
            }

            if (found && ps.fulfiller) {
                StratumTcpServer::ShareResult sr;
                if (msg.result_bool) {
                    sr.status = stratum::capnp::ShareStatus::ACCEPTED;
                    sr.reason = "";
                    m_tcp_server->recordAcceptedShare();
                } else {
                    if (msg.has_error && (msg.error_code == 21 || msg.error_msg.find("stale") != std::string::npos)) {
                        sr.status = stratum::capnp::ShareStatus::STALE;
                        sr.reason = "stale-job";
                    } else {
                        sr.status = stratum::capnp::ShareStatus::REJECTED;
                        sr.reason = "pool-rejected";
                        // The pool difficulty is held as the vardiff floor for the session.
                        auto engine = m_tcp_server->getVardiffEngine();
                        SL_LOG_DEBUG("[UPSTREAM] Pool rejected share: code=" << msg.error_code
                                     << " msg=" << sanitize_log_field(msg.error_msg)
                                     << " filter_diff="
                                     << (engine ? engine->getConfig().min_difficulty : 0.0));
                    }
                    m_tcp_server->recordRejectedShare();
                }
                ps.fulfiller->fulfill(std::move(sr));
            }
        }

    } else if (msg.is_notification) {
        if (msg.method == Sv1Method::SET_DIFFICULTY) {
            if (!msg.params.empty()) {
                double diff = 0.0;
                if (!Sv1Protocol::parse_difficulty_param(msg, diff)) {
                    SL_LOG_WARN("[UPSTREAM] Ignoring invalid pool mining.set_difficulty: "
                                << sanitize_log_field(msg.params[0]));
                    return;
                }
                auto target = target_from_difficulty(diff);
                m_tcp_server->setNetworkTarget(target);
                // The pool rejects anything easier than its own difficulty, so it is
                // also the floor for downstream retargets.
                if (auto engine = m_tcp_server->getVardiffEngine()) {
                    auto cfg = engine->getConfig();
                    cfg.min_difficulty = diff;
                    engine->setConfig(cfg);
                }

                // Push the new floor now instead of waiting for the next vardiff
                // retarget, so nothing easier than the pool difficulty is sent.
                m_tcp_server->setInitialTargetForZeroNominal(true);
                m_tcp_server->setTargetForAll(diff, target);
                m_tcp_server->processPendingBroadcasts();
                SL_LOG_INFO("[UPSTREAM] Pool set difficulty: diff=" << diff);
            }

        } else if (msg.method == Sv1Method::SET_VERSION_MASK) {
            if (!msg.params.empty()) {
                if (auto mask = parse_uint32(msg.params[0], false)) {
                    uint32_t negotiated = *mask & m_config.version_rolling_mask;
                    if (negotiated != 0) {
                        m_version_rolling_mask = negotiated;
                        m_version_rolling_negotiated = true;
                        SL_LOG_INFO("[UPSTREAM] Pool updated version rolling mask: 0x"
                                    << std::hex << negotiated << std::dec);
                    }
                }
            }

        } else if (msg.method == Sv1Method::SET_EXTRANONCE) {
            if (msg.params.size() >= 2) {
                m_extranonce1 = from_hex(msg.params[0]);
                if (auto en2_sz = parse_uint32(msg.params[1], true); en2_sz && *en2_sz > 0 && *en2_sz <= 255) {
                    m_extranonce2_size = static_cast<uint8_t>(*en2_sz);
                }
                SL_LOG_INFO("[UPSTREAM] Pool updated extranonce: extranonce1="
                            << to_hex(m_extranonce1) << " extranonce2_size="
                            << static_cast<int>(m_extranonce2_size));
            }

        } else if (msg.method == Sv1Method::NOTIFY) {
            Sv1NotifyParams notify;
            if (!Sv1Protocol::parse_notify_params(msg, notify)) {
                SL_LOG_WARN("[JOB] Failed to parse pool mining.notify");
                return;
            }

            auto coinb1 = from_hex(notify.coinb1_hex);
            auto coinb2 = from_hex(notify.coinb2_hex);

            MiningJobData job;
            if (!CoinbaseSplitter::parse_coinb_to_job(coinb1, coinb2, m_extranonce1, m_extranonce2_size, job)) {
                SL_LOG_ERROR("[JOB] Failed to parse coinb1/coinb2 into MiningJob");
                return;
            }

            // The pool rebuilds the coinbase itself, so downstream graffiti only fits
            // by shrinking the miner's extranonce2; the fixed scriptSigLen is what
            // bounds it, so no graffiti budget is advertised here.

            auto ver = parse_uint32(notify.version_hex, false);            auto nbits = parse_uint32(notify.nbits_hex, false);
            auto ntime = parse_uint32(notify.ntime_hex, false);
            if (!ver || !nbits || !ntime) {
                SL_LOG_WARN("[JOB] Rejecting pool mining.notify with malformed header fields");
                return;
            }

            uint32_t downstream_job_id = 0;
            SL_LOG_DEBUG("[JOB] notify pool_id=" << notify.job_id << " coinb1=" << notify.coinb1_hex
                                                 << " coinb2=" << notify.coinb2_hex
                                                 << " en1=" << to_hex(m_extranonce1)
                                                 << " ver=" << notify.version_hex
                                                 << " ntime=" << notify.ntime_hex
                                                 << " nbits=" << notify.nbits_hex
                                                 << " prevhash=" << notify.prevhash_hex);
            for (size_t bi = 0; bi < notify.merkle_branches_hex.size(); ++bi) {
                SL_LOG_DEBUG("[JOB]   merkle[" << bi << "]=" << notify.merkle_branches_hex[bi]);
            }
            {
                std::lock_guard<std::mutex> lock(m_jobs_mutex);
                if (notify.clean_jobs) {
                    m_job_ids.clear();
                    m_pool_job_ids.clear();
                    m_job_order.clear();
                }
                auto known = m_pool_job_ids.find(notify.job_id);
                if (known != m_pool_job_ids.end()) {
                    downstream_job_id = known->second;
                } else {
                    // Skip 0 and any id still live after the counter wraps.
                    do {
                        downstream_job_id = m_next_job_id++;
                    } while (downstream_job_id == 0 || m_job_ids.contains(downstream_job_id));
                    m_pool_job_ids.emplace(notify.job_id, downstream_job_id);
                    m_job_ids.emplace(downstream_job_id, DownstreamJob{notify.job_id, *ver});
                    m_job_order.push_back(downstream_job_id);
                    // Clean jobs clear the maps regularly; this bound covers long non-clean runs.
                    while (m_job_order.size() > 256) {
                        uint32_t oldest = m_job_order.front();
                        m_job_order.pop_front();
                        auto dropped = m_job_ids.find(oldest);
                        if (dropped != m_job_ids.end()) {
                            m_pool_job_ids.erase(dropped->second.pool_job_id);
                            m_job_ids.erase(dropped);
                        }
                    }
                }
            }
            job.job_id = downstream_job_id;

            auto ph_sv1 = from_hex(notify.prevhash_hex);
            if (ph_sv1.size() == 32) {
                sv1_prevhash_to_wire(std::span<const uint8_t, 32>(ph_sv1.data(), 32), job.prev_hash);
            }

            job.version = *ver;
            job.nbits = *nbits;
            job.ntime = *ntime;

            job.merkle_path.clear();
            for (const auto& branch_hex : notify.merkle_branches_hex) {
                auto b_bytes = from_hex(branch_hex);
                if (b_bytes.size() == 32) {
                    std::array<uint8_t, 32> b_arr{};
                    std::memcpy(b_arr.data(), b_bytes.data(), 32);
                    job.merkle_path.push_back(b_arr);
                }
            }

            // Build Cap'n Proto MiningJob frame
            ::capnp::MallocMessageBuilder builder;
            auto root = builder.initRoot<stratum::capnp::StratumMessage>();
            auto mj = root.initMiningJob();
            mj.setJobId(job.job_id);
            mj.setVersionRollingMask(m_version_rolling_mask);
            mj.setCoinbaseVersion(job.coinbase_version);
            mj.setCoinbaseSequence(job.coinbase_sequence);
            mj.setCoinbaseLockTime(job.coinbase_lock_time);
            mj.setVersion(job.version);
            mj.setPrevHash(capnp::Data::Reader(job.prev_hash.data(), 32));
            mj.setNbits(job.nbits);
            mj.setNtime(job.ntime);
            mj.setHeight(job.height);
            mj.setScriptSigHead(capnp::Data::Reader(job.script_sig_head.data(), job.script_sig_head.size()));
            mj.setScriptSigTail(capnp::Data::Reader(job.script_sig_tail.data(), job.script_sig_tail.size()));
            if (!job.template_graffiti.empty()) {
                mj.setTemplateGraffiti(capnp::Data::Reader(job.template_graffiti.data(), job.template_graffiti.size()));
            }
            mj.setTemplateVouts(capnp::Data::Reader(job.template_vouts.data(), job.template_vouts.size()));
            mj.setTemplateVoutCount(job.template_vout_count);
            mj.setTotalSats(job.total_sats);
            mj.setUnallocatedSats(0);
            mj.setGraffitiBudget(job.graffiti_budget);
            mj.setScriptSigLen(job.script_sig_len);
            // Headroom below the 8000 WU coinbase limit. The miner extranonce
            // replaces a reserved pool slot, but validators charge it against
            // this budget, so it must be included.
            size_t cb_bytes = coinb1.size() + m_extranonce1.size() + m_extranonce2_size + coinb2.size();
            uint32_t cb_weight = static_cast<uint32_t>(compute_coinbase_weight(cb_bytes, {}));
            mj.setCoinbaseWeightBudget(cb_weight < job.max_coinbase_weight ? job.max_coinbase_weight - cb_weight : 0);
            uint16_t tx_count = job.merkle_path.empty()
                ? 1
                : (job.merkle_path.size() >= 15 ? 0x7fff : static_cast<uint16_t>(1U << job.merkle_path.size()));
            mj.setTxCount(tx_count);

            std::vector<uint8_t> mp_bytes;
            mp_bytes.reserve(job.merkle_path.size() * 32);
            for (const auto& branch : job.merkle_path) {
                mp_bytes.insert(mp_bytes.end(), branch.begin(), branch.end());
            }
            mj.setMerklePath(capnp::Data::Reader(mp_bytes.data(), mp_bytes.size()));

            auto words = capnp::messageToFlatArray(builder);
            auto bytes = words.asBytes();
            std::vector<uint8_t> frame_bytes(bytes.begin(), bytes.end());

            m_tcp_server->queueBroadcast(makeJobBuffer(std::move(frame_bytes)));
            m_tcp_server->processPendingBroadcasts();

            SL_LOG_INFO("[JOB] Broadcasting: id=" << job.job_id
                        << " pool_id=" << notify.job_id
                        << " clean=" << (notify.clean_jobs ? "true" : "false"));

            // A reconnect resets the pool difficulty to its default, so repeat the
            // hashrate-based suggestion once the new session can accept it.
            if (!m_suggested_this_session) {
                m_suggested_this_session = true;
                suggest_pool_difficulty();
            }
        }
    }
}

void Sv1UpstreamBridge::suggest_pool_difficulty() {
    if (!m_pool_conn || !m_pool_conn->isConnected()) {
        return;
    }
    uint64_t total_hashrate = 0;
    {
        std::lock_guard<std::mutex> lock(m_clients_mutex);
        for (const auto& [session_id, rate] : m_client_hashrates) {
            (void)session_id;
            total_hashrate += rate;
        }
    }
    if (total_hashrate == 0) {
        return;
    }

    constexpr double kTargetShareIntervalS = 10.0;
    constexpr double kHashSpace = 4294967296.0;
    double difficulty = static_cast<double>(total_hashrate) * kTargetShareIntervalS / kHashSpace;
    if (difficulty < 1e-9) {
        difficulty = 1e-9;
    }

    uint64_t req_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_submits_mutex);
        req_id = m_next_misc_req_id++;
        if (m_next_misc_req_id >= 100) {
            m_next_misc_req_id = 90;
        }
    }

    if (m_pool_conn->enqueueText(Sv1Protocol::format_suggest_difficulty(req_id, difficulty))) {
        SL_LOG_INFO("[UPSTREAM] Suggested difficulty " << difficulty
                    << " for " << total_hashrate << " H/s downstream");
    }
}

kj::Promise<StratumTcpServer::ShareResult> Sv1UpstreamBridge::handleDownstreamShare(
    const stratum::capnp::SubmitShare::Reader& share,
    std::shared_ptr<ClientSession> session) {

    if (!m_running.load() || !m_pool_conn || !m_pool_conn->isConnected()) {
        StratumTcpServer::ShareResult sr;
        sr.status = stratum::capnp::ShareStatus::STALE;
        sr.reason = "upstream-disconnected";
        if (m_tcp_server) {
            m_tcp_server->recordRejectedShare();
        }
        return sr;
    }

    std::vector<uint8_t> full_en2;
    if (session && !session->session_extranonce.empty()) {
        full_en2.insert(full_en2.end(), session->session_extranonce.begin(), session->session_extranonce.end());
    }
    if (share.hasMinerExtranonce()) {
        auto en_data = share.getMinerExtranonce();
        if (session && !session->session_extranonce.empty() && en_data.size() >= session->session_extranonce.size() &&
            std::equal(session->session_extranonce.begin(), session->session_extranonce.end(), en_data.begin())) {
            full_en2.assign(en_data.begin(), en_data.end());
        } else {
            full_en2.insert(full_en2.end(), en_data.begin(), en_data.end());
        }
    }
    if (share.hasMinerGraffiti()) {
        auto graffiti = share.getMinerGraffiti();
        full_en2.insert(full_en2.end(), graffiti.begin(), graffiti.end());
    }
    if (full_en2.size() < m_extranonce2_size) {
        full_en2.resize(m_extranonce2_size, 0x00);
    } else if (full_en2.size() > m_extranonce2_size) {
        full_en2.resize(m_extranonce2_size);
    }

    std::string pool_job_id;
    uint32_t job_version = 0;
    {
        std::lock_guard<std::mutex> lock(m_jobs_mutex);
        auto it = m_job_ids.find(share.getJobId());
        if (it == m_job_ids.end()) {
            StratumTcpServer::ShareResult sr;
            sr.status = stratum::capnp::ShareStatus::STALE;
            sr.reason = "unknown-job";
            if (m_tcp_server) {
                m_tcp_server->recordRejectedShare();
            }
            return sr;
        }
        pool_job_id = it->second.pool_job_id;
        job_version = it->second.version;
    }

    std::string en2_hex = to_hex(full_en2);
    std::string ntime_hex = to_hex_u32(share.getNtime());
    std::string nonce_hex = to_hex_u32(share.getNonce());
    // BIP 310: mining.submit version_bits carries only the rolled bits inside the
    // negotiated mask, relative to the job version, which stays the base.
    std::string ver_hex = (m_version_rolling_negotiated && share.getVersion() != 0)
        ? to_hex_u32((share.getVersion() ^ job_version) & m_version_rolling_mask)
        : "";

    auto paf = kj::newPromiseAndFulfiller<StratumTcpServer::ShareResult>();

    uint64_t req_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_submits_mutex);
        req_id = m_next_req_id++;
        uint32_t sid = session ? session->session_id : 0;
        m_pending_submits[req_id] = PendingSubmit{sid, share.getShareId(), kj::mv(paf.fulfiller)};
    }

    std::string submit_req = Sv1Protocol::format_submit_request(
        req_id, m_config.user, pool_job_id, en2_hex, ntime_hex, nonce_hex, ver_hex);
    SL_LOG_DEBUG("[SUBMIT] job=" << pool_job_id << " en2=" << en2_hex << " ntime=" << ntime_hex
                                 << " nonce=" << nonce_hex << " ver_bits=" << ver_hex);

    if (!m_pool_conn->enqueueText(submit_req)) {
        PendingSubmit failed;
        {
            std::lock_guard<std::mutex> lock(m_submits_mutex);
            auto it = m_pending_submits.find(req_id);
            if (it != m_pending_submits.end()) {
                failed = std::move(it->second);
                m_pending_submits.erase(it);
            }
        }
        if (failed.fulfiller) {
            StratumTcpServer::ShareResult sr;
            sr.status = stratum::capnp::ShareStatus::STALE;
            sr.reason = "upstream-disconnected";
            if (m_tcp_server) {
                m_tcp_server->recordRejectedShare();
            }
            failed.fulfiller->fulfill(std::move(sr));
        }
    }

    return kj::mv(paf.promise);
}

} // namespace stratum_local
