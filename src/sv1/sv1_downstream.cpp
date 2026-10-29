#include "stratum-local/sv1_downstream.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"
#include "stratum-local/coinbase_splitter.h"
#include "stratum-local/framing.h"
#include <cstring>

namespace stratum_local {

namespace {

constexpr size_t kMaxClientReadBufferBytes = 65536;
constexpr size_t kMaxRecentJobVersions = 64;

} // anonymous namespace

Sv1DownstreamGateway::Sv1DownstreamGateway(
    kj::AsyncIoContext& context,
    Sv1DownstreamConfig config)
    : m_context(context),
      m_config(std::move(config)),
      m_current_diff(m_config.initial_difficulty),
      m_tasks(m_task_error_handler) {

    m_upstream = std::make_unique<UpstreamConnection>(
        m_context,
        m_config.effective_upstream_endpoint(),
        UpstreamConnection::Callbacks{
            .display_name = [this]() { return upstream_name(); },
            .on_connect = [this](kj::AsyncIoStream& stream) { return onUpstreamConnect(stream); },
            .read_loop = [this](kj::AsyncIoStream& stream) { return upstreamReadLoop(stream); },
            .on_disconnect = [this](bool was_connected) { onUpstreamDisconnect(was_connected); },
        });
}

Sv1DownstreamGateway::~Sv1DownstreamGateway() {
    stop();
}

void Sv1DownstreamGateway::stop() {
    if (!m_running.exchange(false)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_sessions_mutex);
        for (auto& [sid, session] : m_sessions) {
            (void)sid;
            if (session) {
                session->is_closed = true;
                session->outbound_chain = kj::READY_NOW;
                session->stream = nullptr;
            }
        }
        m_sessions.clear();
    }
    m_tasks.clear();
    if (m_upstream) {
        m_upstream->stop();
    }
}

kj::Promise<void> Sv1DownstreamGateway::start() {
    // 1. Start periodic telemetry ticker
    // 2. Connect upstream to stratum-locald
    // 3. Concurrently listen downstream for SV1 ASICs
    m_tasks.add(startPeriodicMiningTicker());
    m_upstream->start();
    return listenDownstream();
}

void Sv1DownstreamGateway::updateSlicerGeometryLocked(
    uint8_t budget,
    uint8_t min_budget,
    uint8_t slot_bytes) {

    if (m_slicer &&
        m_slicer_base_extranonce == m_session_extranonce &&
        m_slicer_budget == budget &&
        m_slicer_min_budget == min_budget &&
        m_slicer_slot_bytes == slot_bytes) {
        return;
    }

    m_slicer_base_extranonce = m_session_extranonce;
    m_slicer_budget = budget;
    m_slicer_min_budget = min_budget;
    m_slicer_slot_bytes = slot_bytes;

    if (!m_slicer) {
        m_slicer = std::make_unique<PrefixSlicer>(m_session_extranonce, budget, min_budget, slot_bytes);
    } else {
        m_slicer->set_base(m_session_extranonce, budget, min_budget, slot_bytes);
    }

    // Re-allocate prefixes for any already-connected downstream sessions so active
    // slots stay reserved in the new bitmap and miners stay collision-free.
    for (auto& [sid, sess] : m_sessions) {
        if (!sess || sess->is_closed) {
            continue;
        }
        std::vector<uint8_t> old_en1 = sess->extranonce1;
        uint8_t old_en2 = sess->extranonce2_size;

        auto alloc = m_slicer->allocate();
        if (!alloc.has_value()) {
            // The new geometry has no room for this session's prefix. Keeping the
            // old extranonce would let a later client receive the same slot.
            sess->has_prefix_alloc = false;
            sess->extranonce1.clear();
            SL_LOG_WARN("[NET] Closing SV1 session conn=" << sid
                        << " after extranonce geometry change exhausted prefix slots");
            enqueueClientShutdown(sess);
            continue;
        }

        sess->prefix_alloc = *alloc;
        sess->has_prefix_alloc = true;
        sess->extranonce1 = alloc->session_extranonce;
        sess->extranonce2_size = alloc->extranonce2_len;

        if (sess->subscribed && (sess->extranonce1 != old_en1 || sess->extranonce2_size != old_en2)) {
            if (sess->extranonce_subscribed) {
                auto set_en = std::make_shared<const std::string>(
                    Sv1Protocol::format_set_extranonce(sess->extranonce1, sess->extranonce2_size));
                enqueueToClient(sess, std::move(set_en));
            } else {
                SL_LOG_WARN("[NET] Closing SV1 session conn=" << sid
                            << " after extranonce geometry change (extranonce.subscribe not active)");
                enqueueClientShutdown(sess);
            }
        }
    }
}

void Sv1DownstreamGateway::onUpstreamDisconnect(bool) {
    std::vector<PendingShare> orphaned;
    {
        std::lock_guard<std::mutex> lock(m_shares_mutex);
        orphaned.reserve(m_pending_shares.size());
        for (auto& [share_id, ps] : m_pending_shares) {
            (void)share_id;
            orphaned.push_back(std::move(ps));
        }
        m_pending_shares.clear();
    }

    for (const auto& ps : orphaned) {
        std::shared_ptr<Sv1Session> sess;
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            auto it = m_sessions.find(ps.session_id);
            if (it != m_sessions.end()) {
                sess = it->second;
            }
        }
        if (sess) {
            m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
            auto fail = std::make_shared<const std::string>(
                Sv1Protocol::format_submit_response(ps.req_id_str, false, 20, "Upstream disconnected"));
            enqueueToClient(sess, std::move(fail));
        }
    }
}

kj::Promise<void> Sv1DownstreamGateway::onUpstreamConnect(kj::AsyncIoStream& stream) {
    UpstreamRegistrationConfig reg_cfg;
    reg_cfg.user_identity = !m_config.identity.empty() ? m_config.identity : "stratum-sv1-miner-gateway";
    reg_cfg.nominal_hashrate = m_config.nominal_hashrate;
    reg_cfg.user_agent = m_config.user_agent;
    reg_cfg.expected_magic = m_config.magic;

    return performUpstreamRegistration(
               stream, m_config.effective_upstream_endpoint().to_string(), reg_cfg)
        .then([this](UpstreamSessionInfo info) {
            m_upstream_identity = std::move(info.server_identity);
            m_upstream_agent = std::move(info.server_agent);
            m_session_extranonce = std::move(info.session_extranonce);

            // Initialize default Open-Mode geometry matching m_config.extranonce2_size.
            // The upstream session prefix is prepended by the gateway to its own
            // downstream extranonce1, so it consumes part of the nominal budget.
            size_t upstream_prefix_len = m_session_extranonce.size();
            size_t nominal = (m_config.extranonce2_size > 0)
                ? static_cast<size_t>(m_config.extranonce2_size) + 2
                : 4;
            m_upstream_extranonce2_len = (nominal > upstream_prefix_len)
                ? static_cast<uint8_t>(nominal - upstream_prefix_len)
                : 0;
            uint8_t slot_bytes = 1;
            uint8_t min_budget = 1;
            if (m_config.extranonce2_size > 0 && m_upstream_extranonce2_len > m_config.extranonce2_size) {
                slot_bytes = static_cast<uint8_t>(m_upstream_extranonce2_len - m_config.extranonce2_size);
                min_budget = m_config.extranonce2_size;
            }

            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            updateSlicerGeometryLocked(m_upstream_extranonce2_len, min_budget, slot_bytes);
        });
}

kj::Promise<void> Sv1DownstreamGateway::upstreamReadLoop(kj::AsyncIoStream& stream) {
    if (!m_running.load()) {
        return kj::READY_NOW;
    }

    return runFramedMessageLoop(stream, upstream_name(), [this]() {
        return m_running.load() && m_upstream && m_upstream->isConnected();
    }, [this](const stratum::capnp::StratumMessage::Reader& msg) {
        handleUpstreamMessage(msg);
    });
}

void Sv1DownstreamGateway::handleUpstreamMessage(const stratum::capnp::StratumMessage::Reader& msg) {
    if (msg.isMiningJob()) {
        auto job = msg.getMiningJob();
        MiningJobData jd;
        std::string val_err;
        if (!MessageValidator::validateMiningJob(job, jd, val_err)) {
            SL_LOG_WARN("[JOB] Rejecting invalid upstream MiningJob: " << val_err);
            return;
        }

        auto head = job.getScriptSigHead();
        auto tail = job.getScriptSigTail();
        auto tg = job.getTemplateGraffiti();

        // Derive available extranonce headroom for downstream miners. Any upstream
        // session prefix is part of the miner extranonce space, so subtract it.
        size_t upstream_prefix_len = m_session_extranonce.size();
        if (job.getScriptSigLen() > 0) {
            size_t consumed = head.size() + tail.size() + tg.size() + job.getGraffitiBudget();
            if (job.getScriptSigLen() > consumed) {
                size_t available = job.getScriptSigLen() - consumed;
                m_upstream_extranonce2_len = (available > upstream_prefix_len)
                    ? static_cast<uint8_t>(available - upstream_prefix_len)
                    : 0;
            } else {
                m_upstream_extranonce2_len = 0;
            }
        } else {
            // Open Mode: flexible headroom for downstream miners
            size_t nominal = (m_config.extranonce2_size > 0)
                ? static_cast<size_t>(m_config.extranonce2_size) + 2
                : 4;
            m_upstream_extranonce2_len = (nominal > upstream_prefix_len)
                ? static_cast<uint8_t>(nominal - upstream_prefix_len)
                : 0;
        }

        uint8_t slot_bytes = 1;
        uint8_t min_budget = 1;
        if (m_config.extranonce2_size > 0 && m_upstream_extranonce2_len > m_config.extranonce2_size) {
            slot_bytes = static_cast<uint8_t>(m_upstream_extranonce2_len - m_config.extranonce2_size);
            min_budget = m_config.extranonce2_size;
        }
        bool has_slicer = false;
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            updateSlicerGeometryLocked(m_upstream_extranonce2_len, min_budget, slot_bytes);
            has_slicer = (m_slicer != nullptr);
        }

        auto tvouts = job.getTemplateVouts();
        jd.template_vouts.assign(tvouts.begin(), tvouts.end());
        jd.template_vout_count = job.getTemplateVoutCount();

        uint8_t extranonce1_len = static_cast<uint8_t>(m_session_extranonce.size() + (has_slicer ? slot_bytes : 0));
        uint8_t en2_len = (m_upstream_extranonce2_len >= slot_bytes)
            ? static_cast<uint8_t>(m_upstream_extranonce2_len - slot_bytes)
            : ((m_config.extranonce2_size > 0) ? m_config.extranonce2_size : 4);
        Sv1CoinbaseSplit split;
        if (!CoinbaseSplitter::split_job_to_coinb(jd, extranonce1_len, en2_len, split)) {
            SL_LOG_ERROR("[JOB] Failed to split coinbase for job " << jd.job_id);
            return;
        }

        std::array<uint8_t, 32> swapped_prevhash{};
        wire_prevhash_to_sv1(jd.prev_hash, swapped_prevhash);

        Sv1NotifyParams notify;
        notify.job_id = to_hex_u32(jd.job_id);
        notify.prevhash_hex = to_hex(swapped_prevhash);
        notify.coinb1_hex = to_hex(split.coinb1);
        notify.coinb2_hex = to_hex(split.coinb2);

        auto mp = job.getMerklePath();
        for (size_t i = 0; i + 32 <= mp.size(); i += 32) {
            notify.merkle_branches_hex.push_back(to_hex(std::span<const uint8_t>(mp.begin() + i, 32)));
        }
        notify.version_hex = to_hex_u32(jd.version);
        notify.nbits_hex = to_hex_u32(jd.nbits);
        notify.ntime_hex = to_hex_u32(jd.ntime);

        {
            std::lock_guard<std::mutex> lock(m_job_mutex);
            notify.clean_jobs = (notify.prevhash_hex != m_current_notify.prevhash_hex);
            m_current_notify = notify;
            m_current_job_version = jd.version;
            m_current_version_mask = jd.version_rolling_mask;
            m_has_job = true;

            uint32_t effective_server_mask = (jd.version_rolling_mask != 0)
                ? jd.version_rolling_mask
                : m_config.version_rolling_mask;
            bool updated = false;
            for (auto& entry : m_recent_jobs) {
                if (entry.job_id == jd.job_id) {
                    entry.base_version = jd.version;
                    entry.server_mask = effective_server_mask;
                    updated = true;
                    break;
                }
            }
            if (!updated) {
                if (m_recent_jobs.size() >= kMaxRecentJobVersions) {
                    m_recent_jobs.pop_front();
                }
                m_recent_jobs.push_back(JobVersionEntry{jd.job_id, jd.version, effective_server_mask});
            }
        }

        SL_LOG_INFO("[JOB] Received: height=" << jd.height << " id=" << jd.job_id
                    << " clean=" << (notify.clean_jobs ? "true" : "false"));
        m_tip_height.store(jd.height, std::memory_order_relaxed);
        broadcastVersionMask(currentServerVersionMask());
        broadcastNotify(notify);

    } else if (msg.isSetTarget()) {
        auto st = msg.getSetTarget();
        std::array<uint8_t, 32> target{};
        std::memcpy(target.data(), st.getTarget().begin(), 32);
        double diff = difficulty_from_target(target);
        m_current_diff = diff;
        SL_LOG_INFO("[UPSTREAM] " << upstream_name() << " set target: diff " << format_difficulty(diff));
        broadcastDifficulty(diff);

    } else if (msg.isShareResponse()) {
        auto sr = msg.getShareResponse();
        uint8_t share_id = sr.getShareId();

        PendingShare ps;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(m_shares_mutex);
            auto it = m_pending_shares.find(share_id);
            if (it != m_pending_shares.end()) {
                ps = it->second;
                m_pending_shares.erase(it);
                found = true;
            }
        }

        if (found) {
            std::shared_ptr<Sv1Session> sess;
            {
                std::lock_guard<std::mutex> lock(m_sessions_mutex);
                auto sit = m_sessions.find(ps.session_id);
                if (sit != m_sessions.end()) {
                    sess = sit->second;
                }
            }
            if (sess) {
                bool accepted = (sr.getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
                if (accepted) {
                    m_total_shares_accepted.fetch_add(1, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> lock(m_sessions_mutex);
                    m_total_difficulty_accepted += sess->difficulty;
                } else {
                    m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
                }
                int err_code = 0;
                std::string reason_str = sr.hasReason() ? sr.getReason().cStr() : "";
                if (!accepted) {
                    if (sr.getStatus() == stratum::capnp::ShareStatus::STALE) {
                        err_code = 21;
                    } else {
                        if (reason_str.rfind("stale", 0) == 0) {
                            err_code = 21;
                        } else if (reason_str.rfind("duplicate", 0) == 0) {
                            err_code = 22;
                        } else if (reason_str.rfind("low-difficulty", 0) == 0 || reason_str.rfind("pow-failure", 0) == 0) {
                            err_code = 23;
                        } else {
                            err_code = 20;
                        }
                    }
                }
                auto resp_line = std::make_shared<const std::string>(
                    Sv1Protocol::format_submit_response(ps.req_id_str, accepted, err_code, reason_str.c_str()));
                enqueueToClient(sess, std::move(resp_line));
            }
        }
    }
}

kj::Promise<void> Sv1DownstreamGateway::listenDownstream() {
    auto ep = m_config.effective_listen_endpoint();
    return ep.listen(m_context).then([this, ep](kj::Own<kj::ConnectionReceiver> receiver) {
        auto receiver_ptr = receiver.get();
        SL_LOG_INFO("[NET] Listening: peer=" << ep.to_string() << " role=downstream proto=sv1");
        m_tasks.add(acceptLoop(*receiver_ptr).attach(kj::mv(receiver)));
    });
}

kj::Promise<void> Sv1DownstreamGateway::acceptLoop(kj::ConnectionReceiver& receiver) {
    if (!m_running.load()) {
        return kj::READY_NOW;
    }
    return receiver.accept().then([this, &receiver](kj::Own<kj::AsyncIoStream> client_stream) {
        m_tasks.add(handleClient(kj::mv(client_stream)));
        return acceptLoop(receiver);
    });
}

kj::Promise<void> Sv1DownstreamGateway::handleClient(kj::Own<kj::AsyncIoStream> stream) {
    auto session = std::make_shared<Sv1Session>();
    session->stream = stream.get();
    session->extranonce2_size = m_config.extranonce2_size;
    session->difficulty = m_current_diff;

    uint64_t sid = 0;
    bool prefix_exhausted = false;
    {
        std::lock_guard<std::mutex> lock(m_sessions_mutex);
        if (m_slicer) {
            auto alloc = m_slicer->allocate();
            if (alloc.has_value()) {
                session->prefix_alloc = *alloc;
                session->has_prefix_alloc = true;
                session->extranonce1 = alloc->session_extranonce;
                session->extranonce2_size = alloc->extranonce2_len;
            } else {
                prefix_exhausted = true;
            }
        }
        if (!prefix_exhausted) {
            sid = m_next_session_id++;
            session->session_id = sid;
            m_sessions[sid] = session;
        }
    }

    if (prefix_exhausted) {
        SL_LOG_WARN("[CLIENT REGISTER REJECT] no extranonce prefix available for SV1 session");
        return kj::READY_NOW;
    }

    SL_LOG_INFO("[CLIENT CONNECT] conn=" << sid
                 << " extranonce1=" << to_hex(session->extranonce1));

    struct ClientState {
        kj::Own<kj::AsyncIoStream> stream;
        std::shared_ptr<Sv1Session> session;
    };
    auto state = kj::heap<ClientState>(ClientState{kj::mv(stream), session});

    auto release_session = [this, sid, session]() -> kj::Promise<void> {
        session->is_closed = true;
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            m_sessions.erase(sid);
            if (session->has_prefix_alloc && m_slicer) {
                m_slicer->release(session->prefix_alloc);
                session->has_prefix_alloc = false;
            }
        }
        return kj::mv(session->outbound_chain);
    };

    auto finalize_stream = [sid, session]() {
        session->stream = nullptr;
        session->outbound_chain = kj::READY_NOW;
        SL_LOG_INFO("[CLIENT DISCONNECT] conn=" << sid);
    };

    return clientReadLoop(session)
        .then([release_session]() mutable {
            return release_session();
        }, [sid, release_session](kj::Exception&& e) mutable {
            SL_LOG_DEBUG("[NET] Client conn=" << sid << " disconnected: "
                         << sanitize_log_field(e.getDescription().cStr(), 512));
            return release_session();
        })
        .then([finalize_stream]() {
            finalize_stream();
        }, [finalize_stream](kj::Exception&&) {
            finalize_stream();
        })
        .attach(kj::mv(state));
}

kj::Promise<void> Sv1DownstreamGateway::clientReadLoop(std::shared_ptr<Sv1Session> session) {
    if (!m_running.load() || session->is_closed || session->stream == nullptr) {
        return kj::READY_NOW;
    }

    auto buffer = kj::heapArray<uint8_t>(1024);
    auto slice = buffer.asPtr();

    return session->stream->read(slice.begin(), 1, slice.size()).then([this, session, buffer = kj::mv(buffer)](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0 || session->is_closed) {
            return kj::READY_NOW; // Client closed connection
        }

        session->read_buffer.append(reinterpret_cast<const char*>(buffer.begin()), amount);

        // Process line by line sequentially in arrival order
        size_t newline_pos = std::string::npos;
        while ((newline_pos = session->read_buffer.find('\n')) != std::string::npos) {
            std::string line = session->read_buffer.substr(0, newline_pos);
            session->read_buffer.erase(0, newline_pos + 1);

            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (!line.empty() && !session->is_closed) {
                processClientLine(session, line);
            }
        }

        if (session->read_buffer.size() > kMaxClientReadBufferBytes) {
            return KJ_EXCEPTION(FAILED, "Downstream SV1 client exceeded maximum line length");
        }

        return clientReadLoop(session);
    });
}

void Sv1DownstreamGateway::processClientLine(const std::shared_ptr<Sv1Session>& session, std::string_view line) {
    Sv1Message msg;
    if (!Sv1Protocol::parse_line(line, msg)) {
        return;
    }

    if (msg.method == Sv1Method::SUBSCRIBE) {
        std::vector<uint8_t> en1;
        uint8_t en2_size = 2;
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            session->subscribed = true;
            if (!msg.params.empty()) {
                session->client_agent = msg.params[0];
            }
            en1 = session->extranonce1;
            en2_size = session->extranonce2_size;
        }
        auto resp = std::make_shared<const std::string>(
            Sv1Protocol::format_subscribe_response(msg.id_str, en1, en2_size));
        enqueueToClient(session, std::move(resp));

    } else if (msg.method == Sv1Method::AUTHORIZE) {
        std::string worker;
        std::string agent;
        std::string slot_field;
        std::vector<uint8_t> en1;
        double sess_diff = 1.0;
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            if (!msg.params.empty()) {
                session->worker_name = msg.params[0];
            }
            session->authorized = true;
            worker = session->worker_name;
            agent = session->client_agent;
            en1 = session->extranonce1;
            sess_diff = session->difficulty;
            if (session->has_prefix_alloc) {
                slot_field = " slot=" + std::to_string(session->prefix_alloc.slot_id);
            }
        }
        SL_LOG_INFO("[CLIENT REGISTER] conn=" << session->session_id
                    << slot_field
                    << " en=" << to_hex(en1)
                    << " user=" << sanitize_log_field(worker)
                    << " agent=" << sanitize_log_field(agent.empty() ? "-" : agent)
                    << " initial_diff=" << format_difficulty(sess_diff));

        auto auth_resp = std::make_shared<const std::string>(
            Sv1Protocol::format_authorize_response(msg.id_str, true));
        enqueueToClient(session, std::move(auth_resp));

        uint32_t server_mask = currentServerVersionMask();
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            syncSessionVersionMask(session, server_mask);
        }

        auto diff_msg = std::make_shared<const std::string>(
            Sv1Protocol::format_set_difficulty(sess_diff));
        enqueueToClient(session, std::move(diff_msg));

        std::shared_ptr<const std::string> notify_msg;
        {
            std::lock_guard<std::mutex> lock(m_job_mutex);
            if (m_has_job) {
                notify_msg = std::make_shared<const std::string>(
                    Sv1Protocol::format_notify(m_current_notify));
            }
        }
        if (notify_msg) {
            enqueueToClient(session, std::move(notify_msg));
        }

    } else if (msg.method == Sv1Method::CONFIGURE) {
        uint32_t client_mask = 0xffffffff;
        Sv1Protocol::parse_configure_mask(msg, client_mask);

        uint32_t negotiated = currentServerVersionMask() & client_mask;
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            session->requested_version_mask = client_mask;
            session->version_mask = negotiated;
            session->version_rolling_negotiated = (negotiated != 0);
        }
        auto resp = std::make_shared<const std::string>(
            Sv1Protocol::format_configure_response(msg.id_str, negotiated));
        enqueueToClient(session, std::move(resp));

    } else if (msg.method == Sv1Method::EXTRANONCE_SUBSCRIBE) {
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            session->extranonce_subscribed = true;
        }
        auto resp = std::make_shared<const std::string>(
            Sv1Protocol::format_authorize_response(msg.id_str, true));
        enqueueToClient(session, std::move(resp));

    } else if (msg.method == Sv1Method::SUBMIT) {
        // params: [0: user, 1: job_id, 2: extranonce2, 3: ntime, 4: nonce, (optional) 5: version_bits]
        if (msg.params.size() < 5) {
            m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
            auto fail = std::make_shared<const std::string>(
                Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Missing submit params"));
            enqueueToClient(session, std::move(fail));
            return;
        }

        auto parsed_job_id = parse_uint32(msg.params[1], false);
        if (!parsed_job_id) {
            parsed_job_id = parse_uint32(msg.params[1], true);
        }
        if (!parsed_job_id) {
            m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
            auto fail = std::make_shared<const std::string>(
                Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Invalid job_id"));
            enqueueToClient(session, std::move(fail));
            return;
        }
        uint32_t job_id = *parsed_job_id;

        std::vector<uint8_t> en1;
        uint8_t expected_en2_size = 0;
        bool vr_negotiated = false;
        uint32_t requested_mask = 0;
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            en1 = session->extranonce1;
            expected_en2_size = session->extranonce2_size;
            vr_negotiated = session->version_rolling_negotiated;
            requested_mask = session->requested_version_mask;
        }

        auto en2_bytes = from_hex(msg.params[2]);
        if (msg.params[2].size() != static_cast<size_t>(expected_en2_size) * 2 ||
            en2_bytes.size() != expected_en2_size) {
            m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
            auto fail = std::make_shared<const std::string>(
                Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Invalid extranonce2 size"));
            enqueueToClient(session, std::move(fail));
            return;
        }

        std::vector<uint8_t> miner_en = std::move(en1);
        miner_en.insert(miner_en.end(), en2_bytes.begin(), en2_bytes.end());

        auto parsed_ntime = parse_uint32(msg.params[3], false);
        auto parsed_nonce = parse_uint32(msg.params[4], false);
        if (!parsed_ntime || !parsed_nonce) {
            m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
            auto fail = std::make_shared<const std::string>(
                Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Invalid ntime or nonce"));
            enqueueToClient(session, std::move(fail));
            return;
        }
        uint32_t ntime = *parsed_ntime;
        uint32_t nonce = *parsed_nonce;

        // Look up the job's base nVersion and server mask to reconstruct full 32-bit block nVersion per BIP 310.
        uint32_t base_version = 0x20000000;
        uint32_t job_server_mask = m_config.version_rolling_mask;
        {
            std::lock_guard<std::mutex> lock(m_job_mutex);
            base_version = m_current_job_version;
            if (m_has_job && m_current_version_mask != 0) {
                job_server_mask = m_current_version_mask;
            }
            for (const auto& entry : m_recent_jobs) {
                if (entry.job_id == job_id) {
                    base_version = entry.base_version;
                    job_server_mask = entry.server_mask;
                    break;
                }
            }
        }

        uint32_t sess_mask = vr_negotiated ? (requested_mask & job_server_mask) : 0;
        uint32_t full_version = base_version;

        if (msg.params.size() >= 6 && !msg.params[5].empty()) {
            auto parsed_vbits = parse_uint32(msg.params[5], false);
            if (!parsed_vbits) {
                m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
                auto fail = std::make_shared<const std::string>(
                    Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Invalid version_bits"));
                enqueueToClient(session, std::move(fail));
                return;
            }
            uint32_t version_bits = *parsed_vbits;

            if ((version_bits & ~sess_mask) == 0) {
                // Standard BIP 310: miner sends only the rolled bits within the negotiated mask.
                full_version = (base_version & ~sess_mask) | (version_bits & sess_mask);
            } else if (((version_bits ^ base_version) & ~sess_mask) == 0) {
                // Non-standard miner supplied full nVersion with only permitted mask bits rolled.
                full_version = version_bits;
            } else {
                m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
                auto fail = std::make_shared<const std::string>(
                    Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Invalid version mask"));
                enqueueToClient(session, std::move(fail));
                return;
            }
        }

        if (!m_running.load() || !m_upstream || !m_upstream->isConnected()) {
            m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
            auto fail = std::make_shared<const std::string>(
                Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Upstream disconnected"));
            enqueueToClient(session, std::move(fail));
            return;
        }

        uint8_t share_id = 0;
        {
            std::lock_guard<std::mutex> lock(m_shares_mutex);
            share_id = m_next_share_id++;
            m_pending_shares[share_id] = PendingShare{session->session_id, msg.id_str};
        }

        ::capnp::MallocMessageBuilder submit_msg;
        auto root = submit_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(share_id);
        sub.setJobId(job_id);
        sub.setMinerExtranonce(capnp::Data::Reader(miner_en.data(), miner_en.size()));
        sub.setNonce(nonce);
        sub.setNtime(ntime);
        sub.setVersion(full_version);

        if (!m_upstream->enqueueFrame(submit_msg)) {
            {
                std::lock_guard<std::mutex> lock(m_shares_mutex);
                m_pending_shares.erase(share_id);
            }
            m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
            auto fail = std::make_shared<const std::string>(
                Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Upstream disconnected"));
            enqueueToClient(session, std::move(fail));
        }
    }
}

void Sv1DownstreamGateway::enqueueToClient(
    const std::shared_ptr<Sv1Session>& session,
    std::shared_ptr<const std::string> msg) {

    if (!session || session->is_closed || session->stream == nullptr || !msg || msg->empty()) {
        return;
    }

    auto next_step = session->outbound_chain
        .then([session, msg = std::move(msg)]() mutable -> kj::Promise<void> {
            if (session->is_closed || session->stream == nullptr) {
                return kj::READY_NOW;
            }
            const char* ptr = msg->data();
            size_t len = msg->size();
            return session->stream->write(ptr, len).attach(std::move(msg));
        })
        .catch_([session](kj::Exception&&) {
            session->is_closed = true;
        });

    session->outbound_chain = next_step.eagerlyEvaluate(nullptr);
}

void Sv1DownstreamGateway::enqueueClientShutdown(const std::shared_ptr<Sv1Session>& session) {
    if (!session || session->is_closed || session->stream == nullptr) {
        return;
    }
    session->is_closed = true;
    auto next_step = session->outbound_chain
        .then([session]() {
            if (session->stream != nullptr) {
                session->stream->shutdownWrite();
            }
        })
        .catch_([](kj::Exception&&) {});

    session->outbound_chain = next_step.eagerlyEvaluate(nullptr);
}

void Sv1DownstreamGateway::broadcastNotify(const Sv1NotifyParams& notify) {
    auto msg = std::make_shared<const std::string>(Sv1Protocol::format_notify(notify));
    std::lock_guard<std::mutex> lock(m_sessions_mutex);
    for (auto& [sid, session] : m_sessions) {
        (void)sid;
        if (session && session->authorized) {
            enqueueToClient(session, msg);
        }
    }
}

void Sv1DownstreamGateway::broadcastDifficulty(double diff) {
    auto msg = std::make_shared<const std::string>(Sv1Protocol::format_set_difficulty(diff));
    std::lock_guard<std::mutex> lock(m_sessions_mutex);
    for (auto& [sid, session] : m_sessions) {
        (void)sid;
        if (session) {
            session->difficulty = diff;
            if (session->authorized) {
                enqueueToClient(session, msg);
            }
        }
    }
}

uint32_t Sv1DownstreamGateway::currentServerVersionMask() {
    std::lock_guard<std::mutex> lock(m_job_mutex);
    if (m_has_job && m_current_version_mask != 0) {
        return m_current_version_mask;
    }
    return m_config.version_rolling_mask;
}

void Sv1DownstreamGateway::syncSessionVersionMask(
    const std::shared_ptr<Sv1Session>& session,
    uint32_t server_mask) {

    if (!session || !session->version_rolling_negotiated) {
        return;
    }
    uint32_t mask = server_mask & session->requested_version_mask;
    if (mask == session->version_mask) {
        return;
    }
    session->version_mask = mask;
    auto msg = std::make_shared<const std::string>(Sv1Protocol::format_set_version_mask(mask));
    enqueueToClient(session, std::move(msg));
}

void Sv1DownstreamGateway::broadcastVersionMask(uint32_t server_mask) {
    std::lock_guard<std::mutex> lock(m_sessions_mutex);
    for (auto& [sid, session] : m_sessions) {
        (void)sid;
        syncSessionVersionMask(session, server_mask);
    }
}

kj::Promise<void> Sv1DownstreamGateway::startPeriodicMiningTicker() {
    return m_context.provider->getTimer().afterDelay(60 * kj::SECONDS).then([this]() -> kj::Promise<void> {
        if (!m_running.load()) return kj::READY_NOW;

        size_t active_miners = 0;
        size_t active_observers = 0;
        double total_hashrate = 0.0;
        double total_diff = 0.0;
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            for (const auto& [sid, session] : m_sessions) {
                if (session->authorized) {
                    active_miners++;
                    total_hashrate += (session->difficulty * 4294967296.0) / 10.0;
                } else {
                    active_observers++;
                }
            }
            total_diff = m_total_difficulty_accepted;
        }

        m_ticker.maybeTick(
            active_miners,
            active_observers,
            total_hashrate,
            m_total_shares_accepted.load(std::memory_order_relaxed),
            m_total_shares_rejected.load(std::memory_order_relaxed),
            m_tip_height.load(std::memory_order_relaxed),
            total_diff);

        return startPeriodicMiningTicker();
    });
}

} // namespace stratum_local
