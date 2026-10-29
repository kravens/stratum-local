#include "stratum-local/sv1_downstream.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"
#include "stratum-local/coinbase_splitter.h"
#include "stratum-local/framing.h"
#include <sstream>
#include <iomanip>
#include <unistd.h>

namespace stratum_local {

namespace {

std::string hex32(uint32_t val) {
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(8) << val;
    return ss.str();
}

} // anonymous namespace

Sv1DownstreamGateway::Sv1DownstreamGateway(
    kj::AsyncIoContext& context,
    Sv1DownstreamConfig config)
    : m_context(context),
      m_config(std::move(config)),
      m_current_diff(m_config.initial_difficulty) {}

kj::Promise<void> Sv1DownstreamGateway::start() {
    // 1. Start periodic telemetry ticker
    // 2. Connect upstream to stratum-locald
    // 3. Concurrently listen downstream for SV1 ASICs
    startPeriodicMiningTicker().detach([](kj::Exception&&) {});
    return connectUpstream().then([this]() {
        return listenDownstream();
    });
}

kj::Promise<void> Sv1DownstreamGateway::connectUpstream() {
    auto ep = m_config.effective_upstream_endpoint();
    SL_LOG_INFO("[UPSTREAM] Connecting: peer=" << ep.to_string());

    return ep.connect(m_context)
        .then([this](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            m_upstream_stream = kj::mv(stream);

            UpstreamRegistrationConfig reg_cfg;
            reg_cfg.user_identity = !m_config.identity.empty() ? m_config.identity : "stratum-sv1-miner-gateway";
            reg_cfg.nominal_hashrate = m_config.nominal_hashrate;
            reg_cfg.user_agent = m_config.user_agent;
            reg_cfg.expected_magic = m_config.magic;

            return performUpstreamRegistration(
                       *m_upstream_stream, m_config.effective_upstream_endpoint().to_string(), reg_cfg)
                .then([this](UpstreamSessionInfo info) {
                    m_upstream_identity = std::move(info.server_identity);
                    m_upstream_agent = std::move(info.server_agent);
                    m_session_extranonce = std::move(info.session_extranonce);
                    // The upstream session prefix is prepended by the gateway to its own
                    // downstream extranonce1, so it consumes part of the upstream budget.
                    uint8_t initial_budget = (m_upstream_extranonce2_len > m_session_extranonce.size())
                        ? static_cast<uint8_t>(m_upstream_extranonce2_len - m_session_extranonce.size())
                        : 0;
                    m_slicer = std::make_unique<PrefixSlicer>(m_session_extranonce, initial_budget, 1, 1);
                });
        })
        .then([this]() -> kj::Promise<void> {
            // Spawn upstream reader in background
            upstreamReadLoop().detach([this](kj::Exception&& e) {
                // Teardown cancels the pending read; that is not a failure.
                if (m_running.load()) {
                    SL_LOG_WARN("[UPSTREAM] " << upstream_name() << " disconnected: "
                                << e.getDescription().cStr());
                }
            });
            return kj::READY_NOW;
        })
        .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
            // Teardown cancels the pending connect; that is not a failure.
            if (!m_running.load()) return kj::READY_NOW;
            SL_LOG_WARN("[UPSTREAM] " << m_config.effective_upstream_endpoint().to_string()
                        << " connection failed: " << e.getDescription().cStr() << ". Retrying in 2s...");
            return m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this]() {
                return connectUpstream();
            });
        });
}

kj::Promise<void> Sv1DownstreamGateway::upstreamReadLoop() {
    if (!m_running.load() || m_upstream_stream.get() == nullptr) {
        return kj::READY_NOW;
    }

    return runFramedMessageLoop(*m_upstream_stream, upstream_name(), [this]() {
        return m_running.load() && m_upstream_stream.get() != nullptr;
    }, [this](const stratum::capnp::StratumMessage::Reader& msg) {
        handleUpstreamMessage(msg);
    });
}

void Sv1DownstreamGateway::handleUpstreamMessage(const stratum::capnp::StratumMessage::Reader& msg) {
    if (msg.isMiningJob()) {
        auto job = msg.getMiningJob();
        MiningJobData jd;
        std::string val_err;
        MessageValidator::validateMiningJob(job, jd, val_err);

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
            size_t nominal = (m_config.extranonce2_size > 0) ? static_cast<size_t>(m_config.extranonce2_size + 2) : 4;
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
        if (m_slicer) {
            m_slicer->set_base(m_session_extranonce, m_upstream_extranonce2_len, min_budget, slot_bytes);
        }

        auto tvouts = job.getTemplateVouts();
        jd.template_vouts.assign(tvouts.begin(), tvouts.end());
        jd.template_vout_count = job.getTemplateVoutCount();

        uint8_t extranonce1_len = static_cast<uint8_t>(m_session_extranonce.size() + (m_slicer ? slot_bytes : 0));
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
        notify.job_id = hex32(jd.job_id);
        notify.prevhash_hex = to_hex(swapped_prevhash);
        notify.coinb1_hex = to_hex(split.coinb1);
        notify.coinb2_hex = to_hex(split.coinb2);

        auto mp = job.getMerklePath();
        for (size_t i = 0; i + 32 <= mp.size(); i += 32) {
            notify.merkle_branches_hex.push_back(to_hex(std::span<const uint8_t>(mp.begin() + i, 32)));
        }
        notify.version_hex = hex32(jd.version);
        notify.nbits_hex = hex32(jd.nbits);
        notify.ntime_hex = hex32(jd.ntime);

        {
            std::lock_guard<std::mutex> lock(m_job_mutex);
            notify.clean_jobs = (notify.prevhash_hex != m_current_notify.prevhash_hex);
            m_current_notify = notify;
            m_current_version_mask = jd.version_rolling_mask;
            m_has_job = true;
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
                std::string resp_line = Sv1Protocol::format_submit_response(
                    ps.req_id_str, accepted, err_code, reason_str.c_str());
                sendToClient(*sess, std::move(resp_line)).detach([](kj::Exception&&) {});
            }
        }
    }
}

kj::Promise<void> Sv1DownstreamGateway::listenDownstream() {
    auto ep = m_config.effective_listen_endpoint();
    SL_LOG_INFO("[NET] Listening: peer=" << ep.to_string() << " role=downstream SV1 miners");

    return ep.listen(m_context).then([this](kj::Own<kj::ConnectionReceiver> receiver) {
        auto receiver_ptr = receiver.get();
        return acceptLoop(*receiver_ptr).attach(kj::mv(receiver));
    });
}

kj::Promise<void> Sv1DownstreamGateway::acceptLoop(kj::ConnectionReceiver& receiver) {
    return receiver.accept().then([this, &receiver](kj::Own<kj::AsyncIoStream> client_stream) {
        handleClient(kj::mv(client_stream)).detach([](kj::Exception&& e) {
            SL_LOG_DEBUG("[NET] Client session ended: " << e.getDescription().cStr());
        });
        return acceptLoop(receiver);
    });
}

kj::Promise<void> Sv1DownstreamGateway::handleClient(kj::Own<kj::AsyncIoStream> stream) {
    auto session = std::make_shared<Sv1Session>();
    session->stream = stream.get();
    session->extranonce2_size = m_config.extranonce2_size;
    session->difficulty = m_current_diff;

    // Allocate prefix
    if (m_slicer) {
        auto alloc = m_slicer->allocate();
        if (alloc.has_value()) {
            session->prefix_alloc = *alloc;
            session->extranonce1 = alloc->session_extranonce;
            session->extranonce2_size = alloc->extranonce2_len;
        }
    }

    uint64_t sid = 0;
    {
        std::lock_guard<std::mutex> lock(m_sessions_mutex);
        sid = m_next_session_id++;
        session->session_id = sid;
        m_sessions[sid] = session;
    }

    SL_LOG_DEBUG("[CLIENT CONNECT] conn=" << sid
                 << " extranonce1=" << to_hex(session->extranonce1));

    return clientReadLoop(session).attach(kj::mv(stream)).then([this, sid, session]() {
        // Clean up on disconnect
        std::lock_guard<std::mutex> lock(m_sessions_mutex);
        m_sessions.erase(sid);
        if (m_slicer) {
            m_slicer->release(session->prefix_alloc);
        }
        SL_LOG_INFO("[CLIENT DISCONNECT] conn=" << sid);
    });
}

kj::Promise<void> Sv1DownstreamGateway::clientReadLoop(std::shared_ptr<Sv1Session> session) {
    if (!m_running.load() || session->stream == nullptr) {
        return kj::READY_NOW;
    }

    auto buffer = kj::heapArray<uint8_t>(1024);
    auto slice = buffer.asPtr();

    return session->stream->read(slice.begin(), 1, slice.size()).then([this, session, buffer = kj::mv(buffer)](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return kj::READY_NOW; // Client closed connection
        }

        session->read_buffer.append(reinterpret_cast<const char*>(buffer.begin()), amount);

        // Process line by line
        size_t newline_pos = std::string::npos;
        while ((newline_pos = session->read_buffer.find('\n')) != std::string::npos) {
            std::string line = session->read_buffer.substr(0, newline_pos);
            session->read_buffer.erase(0, newline_pos + 1);

            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (!line.empty()) {
                processClientLine(session, std::move(line)).detach([](kj::Exception&&) {});
            }
        }

        return clientReadLoop(session);
    });
}

kj::Promise<void> Sv1DownstreamGateway::processClientLine(std::shared_ptr<Sv1Session> session, std::string line) {
    Sv1Message msg;
    if (!Sv1Protocol::parse_line(line, msg)) {
        return kj::READY_NOW;
    }

    if (msg.method == Sv1Method::SUBSCRIBE) {
        std::string resp = Sv1Protocol::format_subscribe_response(
            msg.id_str, session->extranonce1, session->extranonce2_size);
        return sendToClient(*session, std::move(resp));

    } else if (msg.method == Sv1Method::AUTHORIZE) {
        if (!msg.params.empty()) {
            session->worker_name = msg.params[0];
        }
        session->authorized = true;
        SL_LOG_INFO("[CLIENT REGISTER] conn=" << session->session_id
                    << " user=" << session->worker_name
                    << " en=" << to_hex(session->extranonce1));

        std::string auth_resp = Sv1Protocol::format_authorize_response(msg.id_str, true);
        std::string diff_msg = Sv1Protocol::format_set_difficulty(session->difficulty);

        std::string notify_msg;
        {
            std::lock_guard<std::mutex> lock(m_job_mutex);
            if (m_has_job) {
                notify_msg = Sv1Protocol::format_notify(m_current_notify);
            }
        }

        uint32_t server_mask = currentServerVersionMask();
        {
            std::lock_guard<std::mutex> lock(m_sessions_mutex);
            syncSessionVersionMask(*session, server_mask);
        }

        return sendToClient(*session, std::move(auth_resp)).then([this, session, diff_msg = std::move(diff_msg), notify_msg = std::move(notify_msg)]() mutable {
            return sendToClient(*session, std::move(diff_msg)).then([this, session, notify_msg = std::move(notify_msg)]() mutable {
                if (!notify_msg.empty()) {
                    return sendToClient(*session, std::move(notify_msg));
                }
                return kj::Promise<void>(kj::READY_NOW);
            });
        });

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
        std::string resp = Sv1Protocol::format_configure_response(msg.id_str, negotiated);
        return sendToClient(*session, std::move(resp));

    } else if (msg.method == Sv1Method::EXTRANONCE_SUBSCRIBE) {
        session->extranonce_subscribed = true;
        std::string resp = Sv1Protocol::format_authorize_response(msg.id_str, true);
        return sendToClient(*session, std::move(resp));

    } else if (msg.method == Sv1Method::SUBMIT) {
        // params: [0: user, 1: job_id, 2: extranonce2, 3: ntime, 4: nonce, (optional) 5: version_bits]
        if (msg.params.size() < 5) {
            std::string fail = Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Missing submit params");
            return sendToClient(*session, std::move(fail));
        }

        uint32_t job_id = 0;
        char* end = nullptr;
        job_id = static_cast<uint32_t>(std::strtoul(msg.params[1].c_str(), &end, 16));
        if (job_id == 0) {
            job_id = static_cast<uint32_t>(std::strtoul(msg.params[1].c_str(), &end, 10));
        }

        auto en2_bytes = from_hex(msg.params[2]);
        std::vector<uint8_t> miner_en = session->extranonce1;
        miner_en.insert(miner_en.end(), en2_bytes.begin(), en2_bytes.end());

        uint32_t ntime = static_cast<uint32_t>(std::strtoul(msg.params[3].c_str(), &end, 16));
        uint32_t nonce = static_cast<uint32_t>(std::strtoul(msg.params[4].c_str(), &end, 16));
        uint32_t version_bits = 0;
        if (msg.params.size() >= 6) {
            version_bits = static_cast<uint32_t>(std::strtoul(msg.params[5].c_str(), &end, 16));
        }

        uint8_t share_id = 0;
        {
            std::lock_guard<std::mutex> lock(m_shares_mutex);
            share_id = m_next_share_id++;
            m_pending_shares[share_id] = PendingShare{session->session_id, msg.id_str};
        }

        if (m_upstream_stream.get() != nullptr) {
            ::capnp::MallocMessageBuilder submit_msg;
            auto root = submit_msg.initRoot<stratum::capnp::StratumMessage>();
            auto sub = root.initSubmitShare();
            sub.setShareId(share_id);
            sub.setJobId(job_id);
            sub.setMinerExtranonce(capnp::Data::Reader(miner_en.data(), miner_en.size()));
            sub.setNonce(nonce);
            sub.setNtime(ntime);
            sub.setVersion(version_bits);

            return writeFrame(*m_upstream_stream, submit_msg);
        } else {
            std::string fail = Sv1Protocol::format_submit_response(msg.id_str, false, 20, "Upstream disconnected");
            return sendToClient(*session, std::move(fail));
        }
    }

    return kj::READY_NOW;
}

kj::Promise<void> Sv1DownstreamGateway::sendToClient(Sv1Session& session, std::string msg) {
    if (session.stream == nullptr) {
        return kj::READY_NOW;
    }
    size_t len = msg.size();
    auto buffer = kj::heapArray<char>(len);
    std::memcpy(buffer.begin(), msg.data(), len);
    auto slice = buffer.asPtr();

    return session.stream->write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

void Sv1DownstreamGateway::broadcastNotify(const Sv1NotifyParams& notify) {
    std::string msg = Sv1Protocol::format_notify(notify);
    std::lock_guard<std::mutex> lock(m_sessions_mutex);
    for (auto& [sid, session] : m_sessions) {
        if (session->authorized) {
            sendToClient(*session, msg).detach([](kj::Exception&&) {});
        }
    }
}

void Sv1DownstreamGateway::broadcastDifficulty(double diff) {
    std::string msg = Sv1Protocol::format_set_difficulty(diff);
    std::lock_guard<std::mutex> lock(m_sessions_mutex);
    for (auto& [sid, session] : m_sessions) {
        session->difficulty = diff;
        if (session->authorized) {
            sendToClient(*session, msg).detach([](kj::Exception&&) {});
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

void Sv1DownstreamGateway::syncSessionVersionMask(Sv1Session& session, uint32_t server_mask) {
    if (!session.version_rolling_negotiated) {
        return;
    }
    uint32_t mask = server_mask & session.requested_version_mask;
    if (mask == session.version_mask) {
        return;
    }
    session.version_mask = mask;
    sendToClient(session, Sv1Protocol::format_set_version_mask(mask))
        .detach([](kj::Exception&&) {});
}

void Sv1DownstreamGateway::broadcastVersionMask(uint32_t server_mask) {
    std::lock_guard<std::mutex> lock(m_sessions_mutex);
    for (auto& [sid, session] : m_sessions) {
        syncSessionVersionMask(*session, server_mask);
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
