#include "stratum-local/tcp_server.h"
#include "stratum-local/message_validator.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include <kj/io.h>
#include <sstream>
#include <iomanip>
#include <iostream>
#include <cstring>
#include "stratum-local/framing.h"

namespace stratum_local {

StratumServer::StratumServer(uint16_t port)
    : m_port(port), m_vardiff(std::make_shared<VardiffEngine>()) {
    // Default network target (diff 1.0 fallback)
    m_network_target = target_from_difficulty(1.0);
}

StratumServer::~StratumServer() = default;

void StratumServer::setNetworkTarget(std::array<uint8_t, 32> net_target) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_network_target = net_target;
}

std::array<uint8_t, 32> StratumServer::getNetworkTarget() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_network_target;
}

void StratumServer::setVardiffEngine(std::shared_ptr<VardiffEngine> engine) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_vardiff = std::move(engine);
}

std::shared_ptr<VardiffEngine> StratumServer::getVardiffEngine() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_vardiff;
}

void StratumServer::setValidator(std::shared_ptr<StratumValidator> validator) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_validator = std::move(validator);
}

std::shared_ptr<StratumValidator> StratumServer::getValidator() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_validator;
}

void StratumServer::setTimer(kj::Timer* timer) {
    m_timer = timer;
    if (m_ticker_enabled.load()) {
        startPeriodicTickerLoop();
    }
}

void StratumServer::enablePeriodicMiningTicker(std::chrono::seconds interval, std::string prefix) {
    m_ticker.setInterval(interval);
    m_ticker.setPrefix(std::move(prefix));
    m_ticker_enabled.store(true);
    startPeriodicTickerLoop();
}

void StratumServer::disablePeriodicMiningTicker() {
    m_ticker_enabled.store(false);
}

void StratumServer::startPeriodicTickerLoop() {
    if (!m_timer || !m_ticker_enabled.load()) {
        return;
    }
    m_timer->afterDelay(60 * kj::SECONDS).then([this]() {
        if (!m_ticker_enabled.load()) return;
        maybeTickMining();
        startPeriodicTickerLoop();
    }).detach([](kj::Exception&&) {});
}

bool StratumServer::maybeTickMining(uint32_t tip_height) {
    auto stats = getMiningStats();
    uint32_t tip = tip_height > 0 ? tip_height : stats.tip_height;
    return m_ticker.maybeTick(
        stats.active_miners,
        stats.active_observers,
        stats.estimated_hashrate_h_s,
        stats.total_shares_accepted,
        stats.total_shares_rejected,
        tip,
        stats.total_difficulty_accepted);
}

kj::Promise<void> StratumServer::writeFrame(kj::AsyncOutputStream& stream, const void* data, size_t size) {
    return ::stratum_local::writeFrame(stream, data, size);
}

kj::Promise<void> StratumServer::writeFrame(kj::AsyncOutputStream& stream, capnp::MessageBuilder& msg) {
    return ::stratum_local::writeFrame(stream, msg);
}

namespace {

JobBuffer frameCapnpMessage(capnp::MessageBuilder& msg) {
    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    uint32_t len_be = htonl(static_cast<uint32_t>(bytes.size()));
    std::vector<uint8_t> buf(4 + bytes.size());
    std::memcpy(buf.data(), &len_be, 4);
    if (bytes.size() > 0) {
        std::memcpy(buf.data() + 4, bytes.begin(), bytes.size());
    }
    return makeJobBuffer(std::move(buf));
}

kj::Promise<void> drainSessionWrites(std::shared_ptr<ClientSession> session) {
    if (!session || session->stream == nullptr || session->outbound_queue.empty()) {
        if (session) {
            session->write_in_flight = false;
        }
        return kj::READY_NOW;
    }

    JobBuffer next = std::move(session->outbound_queue.front());
    session->outbound_queue.pop_front();
    if (!next || next->empty()) {
        return drainSessionWrites(std::move(session));
    }

    auto* stream = session->stream;
    return stream->write(next->data(), next->size())
        .attach(kj::mv(next))
        .then([session = std::move(session)]() mutable {
            return drainSessionWrites(std::move(session));
        });
}

} // anonymous namespace

void StratumServer::enqueueSessionFrame(std::shared_ptr<ClientSession> session, JobBuffer framed_bytes) {
    if (!session || session->stream == nullptr || !framed_bytes || framed_bytes->empty()) {
        return;
    }

    static constexpr size_t kMaxOutboundQueueDepth = 512;
    if (session->outbound_queue.size() >= kMaxOutboundQueueDepth) {
        SL_LOG_WARN("[NET] conn=" << session->session_id
                    << " outbound write queue full (" << session->outbound_queue.size()
                    << " frames), closing stalled client");
        KJ_IF_MAYBE(fd, session->stream->getFd()) {
            ::shutdown(*fd, SHUT_RDWR);
        }
        return;
    }

    session->outbound_queue.push_back(std::move(framed_bytes));
    if (session->write_in_flight) {
        return;
    }

    session->write_in_flight = true;
    session->active_write_promise = drainSessionWrites(session).eagerlyEvaluate(
        [session](kj::Exception&&) {
            if (session) {
                session->outbound_queue.clear();
                session->write_in_flight = false;
            }
        });
}

void StratumServer::enqueueSessionMessage(std::shared_ptr<ClientSession> session, capnp::MessageBuilder& msg) {
    enqueueSessionFrame(std::move(session), frameCapnpMessage(msg));
}

kj::Promise<void> StratumServer::acceptSession(kj::Own<kj::AsyncIoStream> stream) {
    int one = 1;
    try {
        stream->setsockopt(IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    } catch (...) {
        // Ignored for non-socket streams (e.g. in-memory test pipes)
    }
    KJ_IF_MAYBE(fd, stream->getFd()) {
        ::setsockopt(*fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        int keepalive = 1;
        ::setsockopt(*fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
#ifdef TCP_KEEPIDLE
        int idle = 60;
        ::setsockopt(*fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
        int intvl = 10;
        ::setsockopt(*fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
#endif
#ifdef TCP_KEEPCNT
        int cnt = 3;
        ::setsockopt(*fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
#ifdef TCP_USER_TIMEOUT
        unsigned int utimeout = 30000; // 30s
        ::setsockopt(*fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &utimeout, sizeof(utimeout));
#endif
    }

    uint64_t client_num = s_next_client_id.fetch_add(1);
    auto session = std::make_shared<ClientSession>();
    session->session_id = static_cast<uint32_t>(client_num);

    std::array<uint8_t, 32> net_target;
    std::shared_ptr<VardiffEngine> vardiff;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        net_target = m_network_target;
        vardiff = m_vardiff;
    }
    if (vardiff) {
        session->vardiff_state = vardiff->initSession(session->session_id, 0.0f, net_target);
        session->target = session->vardiff_state.current_target;
    } else {
        session->target = target_from_difficulty(1.0);
    }

    uint32_t sid = session->session_id;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions[sid] = session;
    }

    return handleConnection(kj::mv(stream), sid);
}

kj::Promise<void> StratumServer::handleConnection(kj::Own<kj::AsyncIoStream> stream, uint32_t session_id) {
    std::shared_ptr<ClientSession> session;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(session_id);
        if (it == m_sessions.end()) {
            return kj::READY_NOW;
        }
        session = it->second;
    }
    session->stream = stream.get();

    struct ConnectionState {
        kj::Own<kj::AsyncIoStream> stream;
        uint32_t session_id;
        std::shared_ptr<ClientSession> session;
        StratumServer* server;
        uint8_t len_buf[4];

        kj::Promise<void> loop() {
            // 1. Read 4-byte big-endian length prefix with inactivity / drought / handshake timeout.
            // Before registration: 30s handshake timeout protects against Slowloris / unauthenticated hangs.
            // After registration:
            //   - Active miners (nominal_hash_rate > 0 || total_shares_accepted > 0) enforce Vardiff drought timeout.
            //     If silence persists, difficulty is stepped down (SetTarget lifeline) to rescue struggling miners.
            //     Only when silence persists at the minimum difficulty floor is the worker disconnected.
            //   - Passive observers (nominal_hash_rate == 0 && total_shares_accepted == 0) are exempt from timeouts
            //     and maintained by OS TCP keepalives (SO_KEEPALIVE) without timing out on idle reads.
            auto timer = server->getTimer();
            auto inactivity_sec = server->getInactivityTimeout();
            bool is_miner = session->registered &&
                            (session->nominal_hash_rate > 0 || (session->vardiff_state.total_shares_accepted > 0 && !session->vardiff_state.is_proxy));

            bool apply_timeout = false;
            kj::Duration timeout = 30 * kj::SECONDS;

            if (!session->registered) {
                apply_timeout = true;
                timeout = 30 * kj::SECONDS;
            } else if (is_miner) {
                double drought_interval_s = 0.0;
                if (auto vardiff = server->getVardiffEngine()) {
                    auto vcfg = vardiff->getConfig();
                    if (vcfg.target_share_interval_s > 0.0) {
                        drought_interval_s = (vcfg.vardiff_trigger_interval_s > 0.0) ? vcfg.vardiff_trigger_interval_s : 60.0;
                    }
                }
                if (inactivity_sec > 0 && (drought_interval_s <= 0.0 || inactivity_sec < drought_interval_s)) {
                    drought_interval_s = static_cast<double>(inactivity_sec);
                }
                if (drought_interval_s > 0.0) {
                    apply_timeout = true;
                    timeout = static_cast<uint64_t>(drought_interval_s * 1000.0) * kj::MILLISECONDS;
                }
            }

            auto readLenPromise = readExact(*stream, len_buf, 4);
            auto waitPromise = (timer != nullptr && apply_timeout) ? timer->timeoutAfter(timeout, kj::mv(readLenPromise)) : kj::mv(readLenPromise);

            return waitPromise.then([this]() mutable -> kj::Promise<void> {
                session->vardiff_state.at_min_diff_drought = false;
                uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(len_buf));
                if (length == 0 || length > MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
                    return KJ_EXCEPTION(FAILED, "Invalid frame length");
                }

                // 2. Read unpacked Cap'n Proto message body
                size_t word_count = length / sizeof(capnp::word);
                auto words = kj::heapArray<capnp::word>(word_count);
                auto byte_ptr = reinterpret_cast<uint8_t*>(words.begin());

                return readExact(*stream, byte_ptr, length).then([this, words = kj::mv(words)]() mutable -> kj::Promise<void> {
                    return server->dispatchMessage(*stream, session, words.asPtr()).then([this]() {
                        return loop();
                    });
                });
            }).catch_([this](kj::Exception&& e) -> kj::Promise<void> {
                if (e.getType() == kj::Exception::Type::OVERLOADED && session->registered) {
                    auto vardiff = server->getVardiffEngine();
                    if (vardiff && vardiff->getConfig().target_share_interval_s > 0.0) {
                        auto max_target = server->getNetworkTarget();
                        auto vcfg = vardiff->getConfig();
                        double drought_interval_s = (vcfg.vardiff_trigger_interval_s > 0.0) ? vcfg.vardiff_trigger_interval_s : 60.0;
                        auto inactivity_sec = server->getInactivityTimeout();
                        if (inactivity_sec > 0 && inactivity_sec < drought_interval_s) {
                            drought_interval_s = static_cast<double>(inactivity_sec);
                        }

                        double old_diff = session->vardiff_state.current_difficulty;
                        auto res = vardiff->evaluateDrought(session->vardiff_state, max_target, std::chrono::steady_clock::now(), drought_interval_s);

                        if (res.action == RetargetAction::UPDATE_TARGET) {
                            session->target = res.new_target;
                            SL_LOG_INFO("[VARDIFF] conn=" << session_id
                                        << " worker=" << (session->user_identity.empty() ? "unknown" : sanitize_log_field(session->user_identity))
                                        << " retarget: diff " << format_difficulty(old_diff)
                                        << " -> " << format_difficulty(res.new_difficulty));

                            ::capnp::MallocMessageBuilder msg;
                            auto root = msg.initRoot<stratum::capnp::StratumMessage>();
                            auto set_target = root.initSetTarget();
                            set_target.setTarget(capnp::Data::Reader(res.new_target.data(), res.new_target.size()));

                            server->enqueueSessionMessage(session, msg);
                            return loop();
                        } else if (res.action == RetargetAction::FLOOR_TIMEOUT) {
                            SL_LOG_INFO("[CLIENT DISCONNECT] conn=" << session_id
                                        << " worker=" << (session->user_identity.empty() ? "unknown" : sanitize_log_field(session->user_identity))
                                        << " dead: timed out at minimum difficulty floor");
                            return KJ_EXCEPTION(DISCONNECTED, "Worker dead: timed out at minimum difficulty floor");
                        }
                    } else {
                        SL_LOG_INFO("[CLIENT DISCONNECT] conn=" << session_id
                                    << " worker=" << (session->user_identity.empty() ? "unknown" : sanitize_log_field(session->user_identity))
                                    << " inactivity timeout exceeded");
                        return KJ_EXCEPTION(DISCONNECTED, "Worker dead: inactivity timeout exceeded");
                    }
                    return loop();
                }
                return kj::cp(e);
            });
        }
    };

    auto state = kj::heap<ConnectionState>(ConnectionState{kj::mv(stream), session_id, session, this, {0, 0, 0, 0}});
    auto promise = state->loop();
    auto cleanup_session = [this, session, session_id](const std::string& err_desc) {
        if (session->prefix_alloc) {
            if (err_desc.empty()) {
                SL_LOG_INFO("[CLIENT DISCONNECT] conn=" << session_id << " released slot=" << session->prefix_alloc->slot_id);
            } else {
                SL_LOG_INFO("[CLIENT DISCONNECT] conn=" << session_id << " released slot=" << session->prefix_alloc->slot_id
                            << " (" << err_desc << ")");
            }
            m_slicer->release(*session->prefix_alloc);
            session->prefix_alloc.reset();
        } else if (err_desc.empty()) {
            SL_LOG_INFO("[CLIENT DISCONNECT] conn=" << session_id);
        } else {
            SL_LOG_INFO("[CLIENT DISCONNECT] conn=" << session_id << " (" << err_desc << ")");
        }
        // Cancel any in-flight write before ConnectionState drops its AsyncIoStream.
        session->stream = nullptr;
        session->outbound_queue.clear();
        session->active_write_promise = nullptr;
        session->write_in_flight = false;
        if (m_disconnect_callback) {
            m_disconnect_callback(session_id);
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    };
    return promise.then([cleanup_session]() {
        cleanup_session("");
    }).catch_([cleanup_session](kj::Exception&& e) {
        cleanup_session(sanitize_log_field(e.getDescription().cStr(), 512));
    }).attach(kj::mv(state));
}

kj::Promise<void> StratumServer::dispatchMessage(
    kj::AsyncIoStream& stream,
    std::shared_ptr<ClientSession> session,
    kj::ArrayPtr<const capnp::word> words) {

    std::string val_err;
    if (!MessageValidator::validateSingleSegmentWords(words, val_err)) {
        SL_LOG_WARN("[CLIENT DISPATCH] Closing conn=" << session->session_id
                    << " on invalid frame: " << val_err);
        return KJ_EXCEPTION(DISCONNECTED, "Invalid frame: " + val_err);
    }

    capnp::FlatArrayMessageReader reader(words);
    stratum::capnp::StratumMessage::Reader stratum_msg;
    if (!MessageValidator::validateReader(reader, stratum_msg, val_err)) {
        SL_LOG_WARN("[CLIENT DISPATCH] Closing conn=" << session->session_id
                    << " on invalid message: " << val_err);
        return KJ_EXCEPTION(DISCONNECTED, "Invalid message: " + val_err);
    }

    switch (stratum_msg.which()) {
        case stratum::capnp::StratumMessage::REGISTER_REQUEST:
            return handleRegister(stream, session, stratum_msg.getRegisterRequest());
        case stratum::capnp::StratumMessage::SUBMIT_SHARE:
            return handleSubmitShare(stream, session, stratum_msg.getSubmitShare());
        default:
            SL_LOG_WARN("[CLIENT DISPATCH] Closing conn=" << session->session_id
                        << " on unexpected message type from client");
            return KJ_EXCEPTION(DISCONNECTED, "Unexpected message type from client");
    }
}

kj::Promise<void> StratumServer::handleRegister(
    kj::AsyncIoStream& stream,
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    if (session->registered) {
        SL_LOG_WARN("[CLIENT REGISTER] Ignoring duplicate registration for conn=" << session->session_id);
        return kj::READY_NOW;
    }

    ValidatedRegisterRequest vreq;
    std::string val_err;
    MessageValidator::validateRegisterRequest(req, vreq, val_err);
    session->user_identity = std::move(vreq.user_identity);
    session->nominal_hash_rate = vreq.nominal_hash_rate;
    session->user_agent = std::move(vreq.user_agent);

    // Enforce configured pool hashrate cap (BIP §2.1: send REJECTED and close)
    if (m_max_hashrate > 0 && session->nominal_hash_rate > m_max_hashrate) {
        SL_LOG_WARN("[CLIENT REGISTER REJECT] conn=" << session->session_id
                    << " user=" << sanitize_log_field(session->user_identity)
                    << " nominal hashrate " << format_hashrate(static_cast<double>(session->nominal_hash_rate))
                    << " exceeds pool cap " << format_hashrate(static_cast<double>(m_max_hashrate)));
        capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initRegisterResponse();
        resp.setStatus(stratum::capnp::RegisterStatus::REJECTED);
        if (!m_server_identity.empty()) {
            resp.setServerIdentity(m_server_identity);
        }
        resp.setServerAgent(m_server_agent);
        resp.setNetworkMagic(m_network_magic);
        resp.setRejectReason("nominal-hashrate-exceeds-pool-cap");
        return writeFrame(stream, msg).then([]() -> kj::Promise<void> {
            return KJ_EXCEPTION(DISCONNECTED, "Registration rejected: nominal-hashrate-exceeds-pool-cap");
        });
    }

    if (!session->prefix_alloc.has_value()) {
        if (auto alloc = m_slicer->allocate()) {
            session->prefix_alloc = *alloc;
            session->session_extranonce = alloc->session_extranonce;
        } else {
            session->session_extranonce.clear();
        }
    }

    if (!session->prefix_alloc.has_value() || session->session_extranonce.empty()) {
        SL_LOG_WARN("[CLIENT REGISTER REJECT] conn=" << session->session_id
                    << " no extranonce prefix available");
        capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initRegisterResponse();
        resp.setStatus(stratum::capnp::RegisterStatus::REJECTED);
        if (!m_server_identity.empty()) {
            resp.setServerIdentity(m_server_identity);
        }
        resp.setServerAgent(m_server_agent);
        resp.setNetworkMagic(m_network_magic);
        resp.setRejectReason("extranonce-exhausted");
        return writeFrame(stream, msg).then([]() -> kj::Promise<void> {
            return KJ_EXCEPTION(DISCONNECTED, "Registration rejected: extranonce-exhausted");
        });
    }

    session->registered = true;

    std::array<uint8_t, 32> net_target;
    std::shared_ptr<VardiffEngine> vardiff;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        net_target = m_network_target;
        vardiff = m_vardiff;
    }
    if (vardiff) {
        session->vardiff_state = vardiff->initSession(session->session_id, session->nominal_hash_rate, net_target);
        session->target = session->vardiff_state.current_target;
    }

    if (session->nominal_hash_rate > 0) {
        SL_LOG_INFO("[CLIENT REGISTER] conn=" << session->session_id
                    << (session->prefix_alloc ? (" slot=" + std::to_string(session->prefix_alloc->slot_id) + " en=" + to_hex(session->session_extranonce)) : "")
                    << " user=" << sanitize_log_field(session->user_identity)
                    << " nominal=" << format_hashrate(static_cast<double>(session->nominal_hash_rate))
                    << " agent=" << sanitize_log_field(session->user_agent)
                    << " initial_diff=" << format_difficulty(vardiff ? session->vardiff_state.current_difficulty : 1.0));
    } else {
        SL_LOG_INFO("[CLIENT REGISTER] conn=" << session->session_id
                    << (session->prefix_alloc ? (" slot=" + std::to_string(session->prefix_alloc->slot_id) + " en=" + to_hex(session->session_extranonce)) : "")
                    << " user=" << sanitize_log_field(session->user_identity)
                    << " nominal=dynamic"
                    << " agent=" << sanitize_log_field(session->user_agent)
                    << " initial_diff=" << format_difficulty(vardiff ? session->vardiff_state.current_difficulty : 1.0));
    }

    if (m_register_callback) {
        m_register_callback(session, req);
    }

    // 1. Construct RegisterResponse conforming to bip-stratum-local
    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initRegisterResponse();

    resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
    if (!m_server_identity.empty()) {
        resp.setServerIdentity(m_server_identity);
    }
    resp.setServerAgent(m_server_agent);
    resp.setNetworkMagic(m_network_magic);
    resp.setSessionExtranonce(capnp::Data::Reader(session->session_extranonce.data(), session->session_extranonce.size()));

    auto resp_words = capnp::messageToFlatArray(msg);
    auto resp_bytes = resp_words.asBytes();

    // 2. Construct the initial SetTarget frame. With nominalHashRate == 0 the
    // session target is still the vardiff initial target, already clamped to the
    // network floor. Sending it is deferred until a real floor is known in that
    // case, see setInitialTargetForZeroNominal. Dynamic vardiff replaces it later.
    std::vector<uint8_t> target_bytes_vec;
    if (session->nominal_hash_rate > 0 || m_initial_target_for_zero_nominal.load()) {
        capnp::MallocMessageBuilder target_msg;
        auto target_root = target_msg.initRoot<stratum::capnp::StratumMessage>();
        auto set_target = target_root.initSetTarget();
        set_target.setTarget(capnp::Data::Reader(session->target.data(), session->target.size()));

        auto target_words = capnp::messageToFlatArray(target_msg);
        auto target_bytes = target_words.asBytes();
        target_bytes_vec.assign(target_bytes.begin(), target_bytes.end());
    }

    // 3. Deliver cached candidate template immediately upon registration
    // Coalesce RegisterResponse, optional SetTarget, and MiningJob frames into a single TCP write
    JobBuffer current_job;
    if (m_custom_job_provider) {
        current_job = m_custom_job_provider(*session);
    } else {
        std::lock_guard<std::mutex> lock(m_mutex);
        current_job = m_current_job;
    }
    const size_t current_job_size = current_job ? current_job->size() : 0;

    size_t total_len = (4 + resp_bytes.size())
                     + (target_bytes_vec.empty() ? 0 : (4 + target_bytes_vec.size()))
                     + (current_job_size == 0 ? 0 : (4 + current_job_size));
    std::vector<uint8_t> buffer(total_len);
    uint8_t* ptr = buffer.data();

    uint32_t resp_len_be = htonl(static_cast<uint32_t>(resp_bytes.size()));
    std::memcpy(ptr, &resp_len_be, 4);
    ptr += 4;
    std::memcpy(ptr, resp_bytes.begin(), resp_bytes.size());
    ptr += resp_bytes.size();

    if (!target_bytes_vec.empty()) {
        uint32_t target_len_be = htonl(static_cast<uint32_t>(target_bytes_vec.size()));
        std::memcpy(ptr, &target_len_be, 4);
        ptr += 4;
        std::memcpy(ptr, target_bytes_vec.data(), target_bytes_vec.size());
        ptr += target_bytes_vec.size();
    }

    if (current_job_size > 0) {
        uint32_t job_len_be = htonl(static_cast<uint32_t>(current_job_size));
        std::memcpy(ptr, &job_len_be, 4);
        ptr += 4;
        std::memcpy(ptr, current_job->data(), current_job_size);
    }

    enqueueSessionFrame(session, makeJobBuffer(std::move(buffer)));
    return kj::READY_NOW;
}

kj::Promise<void> StratumServer::handleSubmitShare(
    kj::AsyncIoStream& /*stream*/,
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::SubmitShare::Reader& share) {

    if (!session || !session->registered) {
        SL_LOG_WARN("[SHARE REJECT] share=" << static_cast<unsigned int>(share.getShareId())
                    << " unregistered session");
        if (m_validator && m_validator->isEnabled()) {
            m_validator->recordRejectedShare();
        }
        recordRejectedShare();
        capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initShareResponse();
        resp.setShareId(share.getShareId());
        resp.setJobId(share.getJobId());
        resp.setStatus(stratum::capnp::ShareStatus::REJECTED);
        resp.setBlockFound(false);
        resp.setReason("invalid-session");
        if (session) {
            enqueueSessionMessage(session, msg);
        }
        return kj::READY_NOW;
    }

    uint64_t prev_accepted = session->vardiff_state.total_shares_accepted;
    uint64_t prev_rejected = session->vardiff_state.total_shares_rejected;

    auto apply_vardiff = [this, session, prev_accepted, prev_rejected](
        ShareResult& result,
        std::optional<std::array<uint8_t, 32>> override_net_target = std::nullopt) {

        if (!session) return;
        std::shared_ptr<VardiffEngine> vardiff;
        std::array<uint8_t, 32> net_target;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            vardiff = m_vardiff;
            net_target = override_net_target.value_or(m_network_target);
        }
        if (!vardiff) return;

        // Only evaluate if the callback did not already update vardiff_state directly
        if (result.status == stratum::capnp::ShareStatus::ACCEPTED) {
            double share_diff = result.validated_diff > 0.0 ? result.validated_diff : session->vardiff_state.current_difficulty;
            recordAcceptedShare(share_diff);
            if (session->vardiff_state.total_shares_accepted == prev_accepted && !result.new_target.has_value()) {
                double old_diff = session->vardiff_state.current_difficulty;
                result.new_target = vardiff->recordShare(session->vardiff_state, net_target, std::chrono::steady_clock::now(), share_diff);
                if (result.new_target.has_value()) {
                    session->target = *result.new_target;
                    SL_LOG_INFO("[VARDIFF] conn=" << session->session_id
                                << " worker=" << (session->user_identity.empty() ? "unknown" : sanitize_log_field(session->user_identity))
                                << " retarget: diff " << format_difficulty(old_diff)
                                << " -> " << format_difficulty(session->vardiff_state.current_difficulty));
                }
            }
        } else {
            recordRejectedShare();
            if (session->vardiff_state.total_shares_rejected == prev_rejected) {
                vardiff->recordRejectedShare(session->vardiff_state);
            }
        }
    };

    if (m_async_share_callback) {
        return m_async_share_callback(share, session).then([this, session, apply_vardiff, share_id = share.getShareId(), job_id = share.getJobId()](ShareResult result) mutable {
            apply_vardiff(result);
            if (result.new_target.has_value()) {
                capnp::MallocMessageBuilder target_msg;
                auto root = target_msg.initRoot<stratum::capnp::StratumMessage>();
                auto set_target = root.initSetTarget();
                set_target.setTarget(capnp::Data::Reader(result.new_target->data(), result.new_target->size()));
                enqueueSessionMessage(session, target_msg);
            }

            capnp::MallocMessageBuilder msg;
            auto root = msg.initRoot<stratum::capnp::StratumMessage>();
            auto resp = root.initShareResponse();
            resp.setShareId(share_id);
            resp.setJobId(job_id);
            resp.setStatus(result.status);
            resp.setBlockFound(result.block_found);
            if (!result.reason.empty()) {
                resp.setReason(result.reason);
            }
            enqueueSessionMessage(session, msg);
        });
    }

    std::shared_ptr<StratumValidator> validator;
    std::shared_ptr<VardiffEngine> vardiff;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        validator = m_validator;
        vardiff = m_vardiff;
    }

    ShareResult result{stratum::capnp::ShareStatus::ACCEPTED, "", false, std::nullopt};
    std::optional<std::array<uint8_t, 32>> validated_net_target;

    if (validator && validator->isEnabled()) {
        if (!session) {
            SL_LOG_WARN("[SHARE REJECT] share=" << static_cast<unsigned int>(share.getShareId()) << " invalid session");
            result = {stratum::capnp::ShareStatus::REJECTED, "invalid-session", false, std::nullopt};
            validator->recordRejectedShare();
        } else {
            auto val = validator->validateShare(
                share,
                session->session_extranonce,
                session->target,
                &session->vardiff_state,
                vardiff,
                m_max_hashrate,
                session.get());
            if (val.status != stratum::capnp::ShareStatus::ACCEPTED) {
                validator->recordRejectedShare();
                StratumValidator::logShareReject(share.getShareId(), session->user_identity, val.reason, val.detail);
                result = {val.status, val.reason, false, std::nullopt};
                apply_vardiff(result);
            } else {
                validated_net_target = val.net_target;
                if (m_validated_share_callback) {
                    result = m_validated_share_callback(share, session, val);
                    if (result.validated_diff == 0.0) {
                        result.validated_diff = val.target_diff;
                    }
                } else if (m_share_callback) {
                    result = m_share_callback(share, session);
                    if (result.validated_diff == 0.0) {
                        result.validated_diff = val.target_diff;
                    }
                } else {
                    result = {val.status, val.reason, val.meets_network, std::nullopt, val.target_diff};
                }

                if (result.status != stratum::capnp::ShareStatus::ACCEPTED) {
                    validator->recordRejectedShare();
                    apply_vardiff(result);
                } else {
                    validator->recordAcceptedShare();
                    apply_vardiff(result, validated_net_target);
                }
            }
        }
    } else {
        if (m_share_callback) {
            result = m_share_callback(share, session);
        }
        apply_vardiff(result);
    }

    if (result.new_target.has_value()) {
        capnp::MallocMessageBuilder target_msg;
        auto root = target_msg.initRoot<stratum::capnp::StratumMessage>();
        auto set_target = root.initSetTarget();
        set_target.setTarget(capnp::Data::Reader(result.new_target->data(), result.new_target->size()));
        enqueueSessionMessage(session, target_msg);
    }

    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initShareResponse();

    resp.setShareId(share.getShareId());
    resp.setJobId(share.getJobId());
    resp.setStatus(result.status);
    resp.setBlockFound(result.block_found);
    if (!result.reason.empty()) {
        resp.setReason(result.reason);
    }

    enqueueSessionMessage(session, msg);
    return kj::READY_NOW;
}

void StratumServer::setCurrentJob(JobBuffer job) {
    if (job->size() > MAX_FRAME_SIZE) {
        SL_LOG_ERROR("[JOB] Refusing to set MiningJob: payload exceeds 1 MiB ceiling (" << job->size() << " bytes)");
        return;
    }
    try {
        if (job->size() >= sizeof(capnp::word) && job->size() % sizeof(capnp::word) == 0) {
            auto words = kj::ArrayPtr<const capnp::word>(
                reinterpret_cast<const capnp::word*>(job->data()),
                job->size() / sizeof(capnp::word));
            ::capnp::FlatArrayMessageReader reader(words);
            auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
            if (msg.isMiningJob()) {
                uint32_t height = msg.getMiningJob().getHeight();
                if (height > 0) {
                    m_tip_height.store(height, std::memory_order_relaxed);
                }
            }
        }
    } catch (...) {}
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = std::move(job);
}

void StratumServer::queueBroadcast(JobBuffer job) {
    if (job->size() > MAX_FRAME_SIZE) {
        SL_LOG_ERROR("[JOB] Refusing to broadcast MiningJob: payload exceeds 1 MiB ceiling (" << job->size() << " bytes)");
        return;
    }
    try {
        if (job->size() >= sizeof(capnp::word) && job->size() % sizeof(capnp::word) == 0) {
            auto words = kj::ArrayPtr<const capnp::word>(
                reinterpret_cast<const capnp::word*>(job->data()),
                job->size() / sizeof(capnp::word));
            ::capnp::FlatArrayMessageReader reader(words);
            auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
            if (msg.isMiningJob()) {
                uint32_t height = msg.getMiningJob().getHeight();
                if (height > 0) {
                    m_tip_height.store(height, std::memory_order_relaxed);
                }
            }
        }
    } catch (...) {}
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = job;
    m_pending_broadcasts.push_back(std::move(job));
}

void StratumServer::setTargetForAll(
    double new_diff, const std::array<uint8_t, 32>& new_target) {
    if (new_diff <= 0.0) {
        return;
    }

    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto set_target = root.initSetTarget();
    set_target.setTarget(capnp::Data::Reader(new_target.data(), new_target.size()));
    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();

    uint32_t len_be = htonl(static_cast<uint32_t>(bytes.size()));
    std::vector<uint8_t> frame(4 + bytes.size());
    std::memcpy(frame.data(), &len_be, 4);
    std::memcpy(frame.data() + 4, bytes.begin(), bytes.size());

    std::lock_guard<std::mutex> lock(m_mutex);
    bool any = false;
    auto now = std::chrono::steady_clock::now();
    for (auto& [sid, session] : m_sessions) {
        (void)sid;
        if (!session->registered) {
            continue;
        }
        // Keep the easiest recent target valid for the retarget window so shares
        // already in flight are ACKed locally instead of rejected, even across
        // several consecutive step-ups.
        auto& state = session->vardiff_state;
        bool keep_previous = state.previous_target_expiry > now &&
            difficulty_from_target(state.previous_target) < state.current_difficulty;
        if (!keep_previous) {
            state.previous_target = state.current_target;
        }
        // Cover several target lifetimes so the previous target does not
        // expire while the router still sends shares mined under it.
        double retarget_s = m_vardiff ? m_vardiff->getConfig().retarget_interval_s : 30.0;
        state.previous_target_expiry = now +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(std::max(retarget_s, 60.0)));
        session->vardiff_state.current_difficulty = new_diff;
        session->vardiff_state.current_target = new_target;
        session->vardiff_state.window_shares = 0;
        session->vardiff_state.window_start = now;
        session->target = new_target;
        any = true;
    }
    if (any) {
        m_pending_frames.push_back(std::move(frame));
    }
}

void StratumServer::clampTargetCeilingForAll(
    double max_diff, const std::array<uint8_t, 32>& min_target) {
    if (max_diff <= 0.0) {
        return;
    }

    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto set_target = root.initSetTarget();
    set_target.setTarget(capnp::Data::Reader(min_target.data(), min_target.size()));
    auto frame = frameCapnpMessage(msg);

    std::vector<std::shared_ptr<ClientSession>> clamped_sessions;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto now = std::chrono::steady_clock::now();
        const double threshold = max_diff * (1.0 + 1e-6);
        for (auto& [sid, session] : m_sessions) {
            (void)sid;
            if (!session->registered) {
                continue;
            }
            if (session->vardiff_state.current_difficulty <= threshold) {
                continue;
            }
            session->vardiff_state.current_difficulty = max_diff;
            session->vardiff_state.current_target = min_target;
            session->vardiff_state.window_shares = 0;
            session->vardiff_state.window_start = now;
            session->target = min_target;
            if (session->stream != nullptr) {
                clamped_sessions.push_back(session);
            }
        }
    }

    for (const auto& session : clamped_sessions) {
        enqueueSessionFrame(session, frame);
    }
}

void StratumServer::processPendingBroadcasts() {
    std::vector<JobBuffer> pending;
    std::vector<std::vector<uint8_t>> pending_frames;
    std::vector<std::shared_ptr<ClientSession>> sessions_snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pending_broadcasts.empty() && m_pending_frames.empty()) return;
        pending = std::move(m_pending_broadcasts);
        m_pending_broadcasts.clear();
        pending_frames = std::move(m_pending_frames);
        m_pending_frames.clear();

        sessions_snapshot.reserve(m_sessions.size());
        for (const auto& [sid, session] : m_sessions) {
            if (session->registered && session->stream != nullptr) {
                sessions_snapshot.push_back(session);
            }
        }
    }

    for (const auto& job : pending) {
        // 1. Pre-frame the job ONCE: [4-byte BE length] || [job payload]
        // Eliminates N separate heap allocations and memcpys for N connected miners.
        uint32_t len_be = htonl(static_cast<uint32_t>(job->size()));
        std::vector<uint8_t> frame_buf(4 + job->size());
        std::memcpy(frame_buf.data(), &len_be, 4);
        std::memcpy(frame_buf.data() + 4, job->data(), job->size());
        auto frame = makeJobBuffer(std::move(frame_buf));

        // 2. Enqueue serialized unicast writes outside m_mutex.
        // Each session's outbound queue holds a copy of the shared_ptr, keeping the single buffer alive.
        for (const auto& session : sessions_snapshot) {
            enqueueSessionFrame(session, frame);
        }
    }

    for (auto& raw : pending_frames) {
        auto frame = makeJobBuffer(std::move(raw));
        for (const auto& session : sessions_snapshot) {
            enqueueSessionFrame(session, frame);
        }
    }
}

size_t StratumServer::activeClientCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessions.size();
}

double StratumServer::totalActiveDifficulty() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    double total = 0.0;
    for (const auto& [sid, session] : m_sessions) {
        (void)sid;
        if (session->registered) {
            total += session->vardiff_state.current_difficulty;
        }
    }
    return total;
}

StratumServer::MiningStats StratumServer::getMiningStats() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    MiningStats stats;
    auto now = std::chrono::steady_clock::now();
    for (const auto& [sid, session] : m_sessions) {
        (void)sid;
        if (!session->registered) {
            continue;
        }
        if (session->nominal_hash_rate > 0 || session->vardiff_state.total_shares_accepted > 0) {
            stats.active_miners++;
            if (m_vardiff) {
                stats.estimated_hashrate_h_s += m_vardiff->getEstimatedHashrate(session->vardiff_state, now);
            } else {
                stats.estimated_hashrate_h_s += static_cast<double>(session->nominal_hash_rate);
            }
        } else {
            stats.active_observers++;
        }
    }
    stats.active_workers = stats.active_miners + stats.active_observers;
    stats.total_shares_accepted = m_total_shares_accepted.load(std::memory_order_relaxed);
    stats.total_shares_rejected = m_total_shares_rejected.load(std::memory_order_relaxed);
    stats.total_difficulty_accepted = m_total_difficulty_accepted;
    stats.tip_height = m_tip_height.load(std::memory_order_relaxed);
    return stats;
}

std::string StratumServer::generatePrometheusMetrics() const {
    auto stats = getMiningStats();
    size_t count = activeClientCount();
    std::ostringstream oss;
    oss << "# HELP stratum_local_connected_clients Total active connected TCP sockets\n"
        << "# TYPE stratum_local_connected_clients gauge\n"
        << "stratum_local_connected_clients " << count << "\n"
        << "# HELP stratum_local_active_miners Number of active producing miners\n"
        << "# TYPE stratum_local_active_miners gauge\n"
        << "stratum_local_active_miners " << stats.active_miners << "\n"
        << "# HELP stratum_local_active_observers Number of active non-mining observers\n"
        << "# TYPE stratum_local_active_observers gauge\n"
        << "stratum_local_active_observers " << stats.active_observers << "\n";
    return oss.str();
}

kj::Own<kj::ConnectionReceiver> create_reuseport_listener(
    kj::LowLevelAsyncIoProvider& low_level,
    const std::string& bind_address,
    uint16_t port
) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    std::string port_str = std::to_string(port);
    const char* node = (bind_address.empty() || bind_address == "0.0.0.0") ? nullptr : bind_address.c_str();
    struct addrinfo* res = nullptr;
    int rc = ::getaddrinfo(node, port_str.c_str(), &hints, &res);
    if (rc != 0) {
        throw std::runtime_error("getaddrinfo failed for " + bind_address + ":" + port_str + ": " + gai_strerror(rc));
    }

    int listen_fd = -1;
    for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
        int fd = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, p->ai_protocol);
        if (fd < 0) continue;

        int opt = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif
        if (::bind(fd, p->ai_addr, p->ai_addrlen) == 0) {
            if (::listen(fd, 4096) == 0) {
                listen_fd = fd;
                break;
            }
        }
        ::close(fd);
    }
    ::freeaddrinfo(res);

    if (listen_fd < 0) {
        throw std::runtime_error("Failed to bind and listen on " + bind_address + ":" + port_str + ": " + strerror(errno));
    }

    return low_level.wrapListenSocketFd(kj::AutoCloseFd(listen_fd));
}

void StratumServer::broadcastToFilter(
    JobBuffer job_bytes,
    std::function<bool(const ClientSession&)> filter) {

    if (!job_bytes || job_bytes->empty()) return;

    std::vector<std::shared_ptr<ClientSession>> targets;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [sid, session] : m_sessions) {
            if (session && session->registered && filter(*session)) {
                targets.push_back(session);
            }
        }
    }

    if (targets.empty()) return;

    uint32_t len_be = htonl(static_cast<uint32_t>(job_bytes->size()));
    std::vector<uint8_t> frame_buf(4 + job_bytes->size());
    std::memcpy(frame_buf.data(), &len_be, 4);
    std::memcpy(frame_buf.data() + 4, job_bytes->data(), job_bytes->size());
    auto frame = makeJobBuffer(std::move(frame_buf));

    for (const auto& session : targets) {
        enqueueSessionFrame(session, frame);
    }
}

void StratumServer::disconnectAllSessions() {
    m_ticker_enabled.store(false);
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [id, sess] : m_sessions) {
        if (sess && sess->stream) {
            KJ_IF_MAYBE(fd, sess->stream->getFd()) {
                ::shutdown(*fd, SHUT_RDWR);
            }
        }
    }
}

void init_stratum_server(StratumServer& server, const ServerInitOptions& opts) {
    if (!opts.server_identity.empty()) {
        server.setServerIdentity(opts.server_identity);
    }
    if (!opts.server_agent.empty()) {
        server.setServerAgent(opts.server_agent);
    }
    if (opts.magic != 0) {
        server.setNetworkMagic(opts.magic);
    }
    if (opts.inactivity_timeout_seconds != 0) {
        server.setInactivityTimeout(opts.inactivity_timeout_seconds);
    }
    if (opts.vardiff) {
        server.setVardiffEngine(opts.vardiff);
    }
    if (opts.validator) {
        server.setValidator(opts.validator);
    }
    if (opts.max_hashrate != 0) {
        server.setMaxHashrate(opts.max_hashrate);
    }
    if (opts.timer != nullptr) {
        server.setTimer(opts.timer);
    }
    if (opts.enable_mining_ticker) {
        server.enablePeriodicMiningTicker();
    }
    if (opts.slicer) {
        server.setPrefixSlicer(opts.slicer);
    } else if (opts.init_default_slicer) {
        // slot_bytes = 0 selects self-delimiting High-Bit prefixes so the
        // extranonce1 counter scales past the 256 fixed-byte slots.
        server.slicer().set_base({}, 8, 1, 0);
    }
}

} // namespace stratum_local
