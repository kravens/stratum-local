#include "stratum-local/tcp_server.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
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
    }

    uint64_t client_num = m_next_client_id.fetch_add(1);
    auto session = std::make_shared<ClientSession>();
    session->session_id = static_cast<uint32_t>(client_num);

    uint8_t prefix_buf[16] = {0};
    size_t prefix_len = encode_varint7(client_num, prefix_buf);
    session->script_sig_body.assign(prefix_buf, prefix_buf + prefix_len);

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
            // 1. Read 4-byte big-endian length prefix
            return readExact(*stream, len_buf, 4).then([this]() mutable -> kj::Promise<void> {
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
    return promise.then([this, session_id]() {
        std::cout << log_timestamp() << " [CLIENT DISCONNECT] Session ID=" << session_id << std::endl;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    }).catch_([this, session_id](kj::Exception&&) {
        std::cout << log_timestamp() << " [CLIENT DISCONNECT] Session ID=" << session_id << std::endl;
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

    session->user_identity = req.getUserIdentity().cStr();
    session->nominal_hash_rate = req.getNominalHashRate();
    session->vendor = req.getVendor().cStr();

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

    std::cout << log_timestamp() << " [CLIENT REGISTER] ID=" << session->session_id
              << " user=" << session->user_identity
              << " nominal=" << (session->nominal_hash_rate / 1e9f) << " GH/s"
              << " vendor=" << session->vendor
              << " initial_diff=" << format_difficulty(vardiff ? session->vardiff_state.current_difficulty : 1.0)
              << std::endl;

    // Construct RegisterResponse conforming to bip-stratum-local
    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initRegisterResponse();

    resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
    resp.setReason("Stratum Local Server v0.1.0");
    resp.setSessionId(session->session_id);
    resp.setScriptSigBody(capnp::Data::Reader(session->script_sig_body.data(), session->script_sig_body.size()));
    resp.setInitialTarget(capnp::Data::Reader(session->target.data(), session->target.size()));
    resp.setMaxScriptSigLen(100);

    auto send_resp = writeFrame(stream, msg);

    // Deliver cached candidate template immediately upon registration
    std::vector<uint8_t> current_job;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        current_job = m_current_job;
    }
    if (!current_job.empty()) {
        return send_resp.then([this, &stream, job = std::move(current_job)]() mutable {
            return writeFrame(stream, job.data(), job.size());
        });
    }

    return send_resp;
}

kj::Promise<void> StratumTcpServer::handleSubmitShare(
    kj::AsyncIoStream& stream,
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::SubmitShare::Reader& share) {

    ShareResult result{stratum::capnp::ShareStatus::ACCEPTED, "valid-share", false, std::nullopt};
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
            resp.setReason(result.reason);
            resp.setBlockFound(result.block_found);
            return writeFrame(stream, resp_msg);
        });
    }

    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initShareResponse();

    resp.setShareId(share.getShareId());
    resp.setJobId(share.getJobId());
    resp.setStatus(result.status);
    resp.setReason(result.reason);
    resp.setBlockFound(result.block_found);

    return writeFrame(stream, msg);
}

void StratumTcpServer::setCurrentJob(std::vector<uint8_t> job_bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = std::move(job_bytes);
}

std::vector<uint8_t> StratumTcpServer::getCurrentJob() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current_job;
}

void StratumTcpServer::queueBroadcast(std::vector<uint8_t> job_bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = job_bytes;
    m_pending_broadcasts.push_back(std::move(job_bytes));
}

void StratumTcpServer::processPendingBroadcasts() {
    std::vector<std::vector<uint8_t>> pending;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pending_broadcasts.empty()) return;
        pending = std::move(m_pending_broadcasts);
        m_pending_broadcasts.clear();
    }
    for (const auto& job : pending) {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& [sid, session] : m_sessions) {
            (void)sid;
            if (session->stream != nullptr) {
                writeFrame(*session->stream, job.data(), job.size()).detach([](kj::Exception&&) {});
            }
        }
    }
}

void StratumTcpServer::checkIdleRetargets() {
    std::shared_ptr<VardiffEngine> vardiff;
    std::array<uint8_t, 32> net_target;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        vardiff = m_vardiff;
        net_target = m_network_target;
    }
    if (!vardiff) return;

    auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [sid, session] : m_sessions) {
        double silence_s = (session->vardiff_state.last_actual_share_time != std::chrono::steady_clock::time_point{})
            ? std::chrono::duration<double>(now - session->vardiff_state.last_actual_share_time).count()
            : std::chrono::duration<double>(now - session->vardiff_state.last_share_time).count();
        double drought_p = vardiff->getDroughtProbability(session->vardiff_state, now);

        auto new_target_opt = vardiff->checkIdleRetarget(session->vardiff_state, net_target, now);
        if (new_target_opt.has_value() && session->stream != nullptr) {
            session->target = *new_target_opt;
            std::cout << log_timestamp() << " [VARDIFF RESCUE] Worker " << session->user_identity
                      << " (session " << session->session_id << ") silent for " << std::fixed << std::setprecision(1) << silence_s << "s"
                      << " (drought prob=" << std::setprecision(2) << (drought_p * 100.0) << "%)"
                      << " diff eased to " << format_difficulty(session->vardiff_state.current_difficulty) << std::endl;

            // Send SetTarget frame to the miner
            capnp::MallocMessageBuilder target_msg;
            auto root = target_msg.initRoot<stratum::capnp::StratumMessage>();
            auto set_target = root.initSetTarget();
            set_target.setTarget(capnp::Data::Reader(new_target_opt->data(), new_target_opt->size()));
            writeFrame(*session->stream, target_msg).detach([](kj::Exception&&) {});
        }
    }
}

size_t StratumTcpServer::activeClientCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessions.size();
}

std::string StratumTcpServer::generatePrometheusMetrics() const {
    size_t count = activeClientCount();
    std::ostringstream oss;
    oss << "# HELP stratum_local_connected_clients Number of active connected TCP miners\n"
        << "# TYPE stratum_local_connected_clients gauge\n"
        << "stratum_local_connected_clients " << count << "\n";
    return oss.str();
}

} // namespace stratum_local
