#include "stratum-local/tcp_server.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include <kj/io.h>
#include <sstream>
#include <iostream>
#include <cstring>

namespace stratum_local {

namespace {

kj::Promise<void> readExact(kj::AsyncInputStream& stream, uint8_t* buffer, size_t remaining) {
    return stream.read(buffer, 1, remaining).then([&stream, buffer, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Peer disconnected");
        }
        if (amount >= remaining) {
            return kj::READY_NOW;
        }
        return readExact(stream, buffer + amount, remaining - amount);
    });
}

} // anonymous namespace

StratumTcpServer::StratumTcpServer(uint16_t port)
    : m_port(port), m_vardiff(std::make_shared<VardiffEngine>()) {
    // Default network target (regtest/fallback)
    m_network_target = target_from_nbits(0x207fffff);
}

StratumTcpServer::~StratumTcpServer() = default;

void StratumTcpServer::setNetworkTarget(std::array<uint8_t, 32> net_target) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_network_target = net_target;
}

std::array<uint8_t, 32> StratumTcpServer::getNetworkTarget() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_network_target;
}

void StratumTcpServer::setVardiffEngine(std::shared_ptr<VardiffEngine> engine) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_vardiff = std::move(engine);
}

std::shared_ptr<VardiffEngine> StratumTcpServer::getVardiffEngine() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_vardiff;
}

kj::Promise<void> StratumTcpServer::writeFrame(kj::AsyncOutputStream& stream, const void* data, size_t size) {
    uint32_t len_be = htonl(static_cast<uint32_t>(size));
    auto buffer = kj::heapArray<uint8_t>(4 + size);
    std::memcpy(buffer.begin(), &len_be, 4);
    std::memcpy(buffer.begin() + 4, data, size);

    auto slice = buffer.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

kj::Promise<void> StratumTcpServer::writeFrame(kj::AsyncOutputStream& stream, capnp::MessageBuilder& msg) {
    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    return writeFrame(stream, bytes.begin(), bytes.size());
}

kj::Promise<void> StratumTcpServer::acceptSession(kj::Own<kj::AsyncIoStream> stream) {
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
    if (auto alloc = m_slicer.allocate()) {
        session->prefix_alloc = *alloc;
        session->worker_prefix = alloc->worker_prefix;
    } else {
        session->worker_prefix = 0;
    }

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
        session->target = target_from_nbits(0x207fffff);
    }

    uint32_t sid = session->session_id;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions[sid] = session;
    }

    return handleConnection(kj::mv(stream), sid);
}

kj::Promise<void> StratumTcpServer::handleConnection(kj::Own<kj::AsyncIoStream> stream, uint32_t session_id) {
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
        StratumTcpServer* server;
        uint8_t len_buf[4];

        kj::Promise<void> loop() {
            // 1. Read 4-byte big-endian length prefix with inactivity / handshake timeout
            auto timer = server->getTimer();
            auto timeout = session->registered ? (server->getInactivityTimeout() * kj::SECONDS) : (30 * kj::SECONDS);

            auto readLenPromise = readExact(*stream, len_buf, 4);
            auto waitPromise = (timer != nullptr) ? timer->timeoutAfter(timeout, kj::mv(readLenPromise)) : kj::mv(readLenPromise);

            return waitPromise.then([this]() mutable -> kj::Promise<void> {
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
            });
        }
    };

    auto state = kj::heap<ConnectionState>(ConnectionState{kj::mv(stream), session_id, session, this, {0, 0, 0, 0}});
    auto promise = state->loop();
    return promise.then([this, session, session_id]() {
        SL_LOG_INFO("[CLIENT DISCONNECT] Session ID=" << session_id);
        session->stream = nullptr;
        if (session->prefix_alloc) {
            m_slicer.release(*session->prefix_alloc);
            session->prefix_alloc.reset();
        }
        if (m_disconnect_callback) {
            m_disconnect_callback(session_id);
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    }).catch_([this, session, session_id](kj::Exception&& e) {
        SL_LOG_INFO("[CLIENT DISCONNECT] Session ID=" << session_id << " (" << e.getDescription().cStr() << ")");
        session->stream = nullptr;
        if (session->prefix_alloc) {
            m_slicer.release(*session->prefix_alloc);
            session->prefix_alloc.reset();
        }
        if (m_disconnect_callback) {
            m_disconnect_callback(session_id);
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    }).attach(kj::mv(state));
}

kj::Promise<void> StratumTcpServer::dispatchMessage(
    kj::AsyncIoStream& stream,
    std::shared_ptr<ClientSession> session,
    kj::ArrayPtr<const capnp::word> words) {

    try {
        capnp::FlatArrayMessageReader reader(words);
        auto stratum_msg = reader.getRoot<stratum::capnp::StratumMessage>();

        switch (stratum_msg.which()) {
            case stratum::capnp::StratumMessage::REGISTER_REQUEST:
                return handleRegister(stream, session, stratum_msg.getRegisterRequest());
            case stratum::capnp::StratumMessage::SUBMIT_SHARE:
                return handleSubmitShare(stream, session, stratum_msg.getSubmitShare());
            default:
                // Ignore unhandled messages for forward compatibility
                return kj::READY_NOW;
        }
    } catch (const kj::Exception& e) {
        return KJ_EXCEPTION(FAILED, "Malformed Cap'n Proto frame");
    }
}

kj::Promise<void> StratumTcpServer::handleRegister(
    kj::AsyncIoStream& stream,
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    if (session->registered) {
        SL_LOG_WARN("[CLIENT REGISTER] Ignoring duplicate registration for session ID=" << session->session_id);
        return kj::READY_NOW;
    }

    std::string user_id = req.getUserIdentity().cStr();
    if (user_id.size() > 64) user_id.resize(64);
    session->user_identity = std::move(user_id);

    session->nominal_hash_rate = req.getNominalHashRate();

    std::string agent = req.getUserAgent().cStr();
    if (agent.size() > 128) agent.resize(128);
    session->user_agent = std::move(agent);

    // Enforce configured pool hashrate cap
    if (m_max_hashrate > 0 && session->nominal_hash_rate > m_max_hashrate) {
        SL_LOG_WARN("[CLIENT REGISTER REJECT] Session ID=" << session->session_id
                    << " user=" << session->user_identity
                    << " nominal hashrate " << format_hashrate(static_cast<double>(session->nominal_hash_rate))
                    << " exceeds pool cap " << format_hashrate(static_cast<double>(m_max_hashrate)));
        capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initRegisterResponse();
        resp.setStatus(stratum::capnp::RegisterStatus::REJECTED);
        resp.setServerAgent("stratum-locald/0.1.0");
        resp.setNetworkMagic(m_network_magic);
        resp.setRejectReason("nominal-hashrate-exceeds-pool-cap");
        return writeFrame(stream, msg);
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

    if (m_register_callback) {
        m_register_callback(session, req);
    }

    SL_LOG_INFO("[CLIENT REGISTER] ID=" << session->session_id
                << " user=" << session->user_identity
                << " nominal=" << format_hashrate(static_cast<double>(session->nominal_hash_rate))
                << " agent=" << session->user_agent
                << " initial_diff=" << format_difficulty(vardiff ? session->vardiff_state.current_difficulty : 1.0));

    // 1. Construct RegisterResponse conforming to bip-stratum-local
    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initRegisterResponse();

    resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
    resp.setServerAgent("stratum-locald/0.1.0");
    resp.setNetworkMagic(m_network_magic);
    resp.setWorkerPrefix(session->worker_prefix);
    resp.setRejectReason("");

    // 2. Construct initial SetTarget frame
    capnp::MallocMessageBuilder target_msg;
    auto target_root = target_msg.initRoot<stratum::capnp::StratumMessage>();
    auto set_target = target_root.initSetTarget();
    set_target.setTarget(capnp::Data::Reader(session->target.data(), session->target.size()));

    auto resp_words = capnp::messageToFlatArray(msg);
    auto resp_bytes = resp_words.asBytes();
    auto target_words = capnp::messageToFlatArray(target_msg);
    auto target_bytes = target_words.asBytes();

    // 3. Deliver cached candidate template immediately upon registration
    // Coalesce RegisterResponse, SetTarget, and MiningJob frames into a single TCP write
    std::vector<uint8_t> current_job;
    if (m_custom_job_provider) {
        current_job = m_custom_job_provider(*session);
    } else {
        std::lock_guard<std::mutex> lock(m_mutex);
        current_job = m_current_job;
    }

    size_t total_len = (4 + resp_bytes.size()) + (4 + target_bytes.size())
                     + (current_job.empty() ? 0 : (4 + current_job.size()));
    auto buffer = kj::heapArray<uint8_t>(total_len);
    uint8_t* ptr = buffer.begin();

    uint32_t resp_len_be = htonl(static_cast<uint32_t>(resp_bytes.size()));
    std::memcpy(ptr, &resp_len_be, 4);
    ptr += 4;
    std::memcpy(ptr, resp_bytes.begin(), resp_bytes.size());
    ptr += resp_bytes.size();

    uint32_t target_len_be = htonl(static_cast<uint32_t>(target_bytes.size()));
    std::memcpy(ptr, &target_len_be, 4);
    ptr += 4;
    std::memcpy(ptr, target_bytes.begin(), target_bytes.size());
    ptr += target_bytes.size();

    if (!current_job.empty()) {
        uint32_t job_len_be = htonl(static_cast<uint32_t>(current_job.size()));
        std::memcpy(ptr, &job_len_be, 4);
        ptr += 4;
        std::memcpy(ptr, current_job.data(), current_job.size());
    }

    auto slice = buffer.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

kj::Promise<void> StratumTcpServer::handleSubmitShare(
    kj::AsyncIoStream& stream,
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::SubmitShare::Reader& share) {

    if (m_async_share_callback) {
        return m_async_share_callback(share, session).then([this, &stream, share_id = share.getShareId(), job_id = share.getJobId()](ShareResult result) {
            if (result.new_target.has_value()) {
                capnp::MallocMessageBuilder target_msg;
                auto root = target_msg.initRoot<stratum::capnp::StratumMessage>();
                auto set_target = root.initSetTarget();
                set_target.setTarget(capnp::Data::Reader(result.new_target->data(), result.new_target->size()));

                return writeFrame(stream, target_msg).then([this, &stream, share_id, job_id, result]() {
                    capnp::MallocMessageBuilder resp_msg;
                    auto root = resp_msg.initRoot<stratum::capnp::StratumMessage>();
                    auto resp = root.initShareResponse();
                    resp.setShareId(share_id);
                    resp.setJobId(job_id);
                    resp.setStatus(result.status);
                    resp.setBlockFound(result.block_found);
                    resp.setReason(result.reason);
                    return writeFrame(stream, resp_msg);
                });
            }

            capnp::MallocMessageBuilder msg;
            auto root = msg.initRoot<stratum::capnp::StratumMessage>();
            auto resp = root.initShareResponse();
            resp.setShareId(share_id);
            resp.setJobId(job_id);
            resp.setStatus(result.status);
            resp.setBlockFound(result.block_found);
            resp.setReason(result.reason);
            return writeFrame(stream, msg);
        });
    }

    ShareResult result{stratum::capnp::ShareStatus::ACCEPTED, "valid", false, std::nullopt};
    if (m_share_callback) {
        result = m_share_callback(share, session);
    }

    if (result.new_target.has_value()) {
        capnp::MallocMessageBuilder target_msg;
        auto root = target_msg.initRoot<stratum::capnp::StratumMessage>();
        auto set_target = root.initSetTarget();
        set_target.setTarget(capnp::Data::Reader(result.new_target->data(), result.new_target->size()));

        return writeFrame(stream, target_msg).then([this, &stream, share_id = share.getShareId(), job_id = share.getJobId(), result]() {
            capnp::MallocMessageBuilder resp_msg;
            auto root = resp_msg.initRoot<stratum::capnp::StratumMessage>();
            auto resp = root.initShareResponse();
            resp.setShareId(share_id);
            resp.setJobId(job_id);
            resp.setStatus(result.status);
            resp.setBlockFound(result.block_found);
            resp.setReason(result.reason);
            return writeFrame(stream, resp_msg);
        });
    }

    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initShareResponse();

    resp.setShareId(share.getShareId());
    resp.setJobId(share.getJobId());
    resp.setStatus(result.status);
    resp.setBlockFound(result.block_found);
    resp.setReason(result.reason);

    return writeFrame(stream, msg);
}

void StratumTcpServer::setCurrentJob(std::vector<uint8_t> job_bytes) {
    if (job_bytes.size() > MAX_MINING_JOB_SIZE) {
        SL_LOG_ERROR("Refusing to set MiningJob: payload exceeds 16 KiB ceiling (" << job_bytes.size() << " bytes)");
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = std::move(job_bytes);
}

std::vector<uint8_t> StratumTcpServer::getCurrentJob() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current_job;
}

void StratumTcpServer::queueBroadcast(std::vector<uint8_t> job_bytes) {
    if (job_bytes.size() > MAX_MINING_JOB_SIZE) {
        SL_LOG_ERROR("Refusing to broadcast MiningJob: payload exceeds 16 KiB ceiling (" << job_bytes.size() << " bytes)");
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = job_bytes;
    m_pending_broadcasts.push_back(std::move(job_bytes));
}

void StratumTcpServer::processPendingBroadcasts() {
    std::vector<std::vector<uint8_t>> pending;
    std::vector<std::shared_ptr<ClientSession>> sessions_snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pending_broadcasts.empty()) return;
        pending = std::move(m_pending_broadcasts);
        m_pending_broadcasts.clear();

        sessions_snapshot.reserve(m_sessions.size());
        for (const auto& [sid, session] : m_sessions) {
            if (session->stream != nullptr) {
                sessions_snapshot.push_back(session);
            }
        }
    }

    for (const auto& job : pending) {
        // 1. Pre-frame the job ONCE: [4-byte BE length] || [job payload]
        // Eliminates N separate heap allocations and memcpys for N connected miners.
        uint32_t len_be = htonl(static_cast<uint32_t>(job.size()));
        std::vector<uint8_t> frame_buf(4 + job.size());
        std::memcpy(frame_buf.data(), &len_be, 4);
        std::memcpy(frame_buf.data() + 4, job.data(), job.size());
        auto frame = std::make_shared<const std::vector<uint8_t>>(std::move(frame_buf));

        // 2. Dispatch unicast writes outside m_mutex.
        // Each write promise attaches a copy of the shared_ptr, keeping the single buffer alive.
        for (const auto& session : sessions_snapshot) {
            if (session->stream != nullptr) {
                auto frame_ref = frame;
                session->stream->write(frame->data(), frame->size())
                    .attach(kj::mv(frame_ref))
                    .detach([](kj::Exception&&) {});
            }
        }
    }
}

size_t StratumTcpServer::activeClientCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessions.size();
}

StratumTcpServer::MiningStats StratumTcpServer::getMiningStats() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    MiningStats stats;
    stats.active_workers = m_sessions.size();
    for (const auto& [sid, session] : m_sessions) {
        (void)sid;
        if (m_vardiff) {
            stats.estimated_hashrate_h_s += m_vardiff->getEstimatedHashrate(session->vardiff_state);
        } else if (session->nominal_hash_rate > 0) {
            stats.estimated_hashrate_h_s += static_cast<double>(session->nominal_hash_rate);
        }
    }
    return stats;
}

std::string StratumTcpServer::generatePrometheusMetrics() const {
    size_t count = activeClientCount();
    std::ostringstream oss;
    oss << "# HELP stratum_local_connected_clients Number of active connected TCP miners\n"
        << "# TYPE stratum_local_connected_clients gauge\n"
        << "stratum_local_connected_clients " << count << "\n";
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

void StratumTcpServer::broadcastToFilter(
    const std::vector<uint8_t>& job_bytes,
    std::function<bool(const ClientSession&)> filter) {

    if (job_bytes.empty()) return;

    std::vector<std::shared_ptr<ClientSession>> targets;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [sid, session] : m_sessions) {
            if (session && filter(*session)) {
                targets.push_back(session);
            }
        }
    }

    if (targets.empty()) return;

    uint32_t len_be = htonl(static_cast<uint32_t>(job_bytes.size()));
    std::vector<uint8_t> frame_buf(4 + job_bytes.size());
    std::memcpy(frame_buf.data(), &len_be, 4);
    std::memcpy(frame_buf.data() + 4, job_bytes.data(), job_bytes.size());
    auto frame = std::make_shared<const std::vector<uint8_t>>(std::move(frame_buf));

    for (const auto& session : targets) {
        if (session->stream != nullptr) {
            auto frame_ref = frame;
            session->stream->write(frame->data(), frame->size())
                .attach(kj::mv(frame_ref))
                .detach([](kj::Exception&&) {});
        }
    }
}

void StratumTcpServer::disconnectAllSessions() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [id, sess] : m_sessions) {
        if (sess && sess->stream) {
            KJ_IF_MAYBE(fd, sess->stream->getFd()) {
                ::shutdown(*fd, SHUT_RDWR);
            }
        }
    }
}

} // namespace stratum_local
