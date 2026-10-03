#include "stratum-local/ws_server.h"

#include <capnp/serialize.h>
#include <kj/debug.h>
#include <sstream>
#include <iostream>

namespace stratum_local {

StratumWsServer::StratumWsServer(uint16_t port)
    : m_port(port),
      m_hdr_sec_websocket_protocol(m_header_table_builder.add("Sec-WebSocket-Protocol")),
      m_header_table(m_header_table_builder.build()) {}

StratumWsServer::~StratumWsServer() = default;

kj::Promise<void> StratumWsServer::request(
    kj::HttpMethod /*method*/,
    kj::StringPtr url,
    const kj::HttpHeaders& headers,
    kj::AsyncInputStream& /*requestBody*/,
    Response& response) {

    // 1. Handle WebSocket Upgrade Handshake
    std::cout << "[WS_SERVER] HTTP Request: " << url.cStr() << " isWebSocket=" << headers.isWebSocket() << std::endl;
    if (headers.isWebSocket()) {
        auto subprotocol = headers.get(m_hdr_sec_websocket_protocol);
        bool protocol_matched = false;
        std::string selected_protocol = "stratum-local.capnp.v1";

        KJ_IF_MAYBE(proto, subprotocol) {
            std::string_view sv(proto->cStr(), proto->size());
            if (sv.find("stratum-local.capnp.v1") != std::string_view::npos) {
                selected_protocol = "stratum-local.capnp.v1";
                protocol_matched = true;
            } else if (sv.find("stratum-ws.capnp.v1") != std::string_view::npos) {
                selected_protocol = "stratum-ws.capnp.v1";
                protocol_matched = true;
            }
        }

        if (!protocol_matched) {
            // Reject WebSocket if required subprotocol is not proposed
            std::cout << "[WS_SERVER] Subprotocol mismatch!" << std::endl;
            return response.sendError(400, "Bad Request: Sec-WebSocket-Protocol stratum-local.capnp.v1 required", *m_header_table);
        }

        // Accept WebSocket upgrade
        kj::HttpHeaders resp_headers(*m_header_table);
        resp_headers.set(m_hdr_sec_websocket_protocol, selected_protocol);
        auto ws = response.acceptWebSocket(resp_headers);
        std::cout << "[WS_SERVER] WebSocket upgrade accepted!" << std::endl;
        return acceptSession(kj::mv(ws));
    }

    // 2. HTTP Route: Prometheus Metrics (/metrics)
    if (url == "/metrics" || url.startsWith("/metrics?")) {
        std::string metrics = generatePrometheusMetrics();
        kj::HttpHeaders resp_headers(*m_header_table);
        resp_headers.set(kj::HttpHeaderId::CONTENT_TYPE, "text/plain; version=0.0.4");
        auto out = response.send(200, "OK", resp_headers, metrics.size());
        return out->write(metrics.data(), metrics.size());
    }

    // 3. HTTP Route: Status JSON (/)
    std::ostringstream json;
    json << "{\n"
         << "  \"service\": \"stratum-locald\",\n"
         << "  \"version\": \"0.1.0\",\n"
         << "  \"protocol\": \"stratum-local.capnp.v1\",\n"
         << "  \"active_clients\": " << m_sessions.size() << "\n"
         << "}\n";
    std::string json_str = json.str();

    kj::HttpHeaders resp_headers(*m_header_table);
    resp_headers.set(kj::HttpHeaderId::CONTENT_TYPE, "application/json");
    auto out = response.send(200, "OK", resp_headers, json_str.size());
    return out->write(json_str.data(), json_str.size());
}

kj::Promise<void> StratumWsServer::acceptSession(kj::Own<kj::WebSocket> ws) {
    uint64_t client_num = m_next_client_id.fetch_add(1);
    auto session = std::make_shared<WsClientSession>();
    session->session_id = static_cast<uint32_t>(client_num);

    uint8_t prefix_buf[16] = {0};
    size_t prefix_len = encode_varint7(client_num, prefix_buf);
    session->script_sig_body.assign(prefix_buf, prefix_buf + prefix_len);

    std::fill(session->target.begin(), session->target.end(), 0x00);
    session->target[30] = 0x01; // initial share target

    uint32_t sid = session->session_id;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions[sid] = session;
    }

    return handleConnection(kj::mv(ws), sid);
}

kj::Promise<void> StratumWsServer::handleConnection(kj::Own<kj::WebSocket> ws, uint32_t session_id) {
    std::shared_ptr<WsClientSession> session;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(session_id);
        if (it == m_sessions.end()) {
            return kj::READY_NOW;
        }
        session = it->second;
    }
    session->ws = ws.get();

    struct ConnectionState {
        kj::Own<kj::WebSocket> ws;
        uint32_t session_id;
        std::shared_ptr<WsClientSession> session;
        StratumWsServer* server;

        kj::Promise<void> loop() {
            return ws->receive(65536).then([this](kj::WebSocket::Message msg) mutable -> kj::Promise<void> {
                if (msg.is<kj::Array<kj::byte>>()) {
                    auto& array = msg.get<kj::Array<kj::byte>>();
                    return server->dispatchMessage(*ws, session, array.asPtr()).then([this]() {
                        return loop();
                    });
                } else if (msg.is<kj::String>()) {
                    return ws->close(1003, "Text frames unsupported; use binary Cap'n Proto frames.");
                } else if (msg.is<kj::WebSocket::Close>()) {
                    return kj::READY_NOW;
                }
                return kj::READY_NOW;
            });
        }
    };

    auto state = kj::heap<ConnectionState>(ConnectionState{kj::mv(ws), session_id, session, this});
    auto promise = state->loop();
    return promise.then([this, session_id]() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    }).catch_([this, session_id](kj::Exception&&) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    }).attach(kj::mv(state));
}

kj::Promise<void> StratumWsServer::dispatchMessage(
    kj::WebSocket& ws,
    std::shared_ptr<WsClientSession> session,
    kj::ArrayPtr<const kj::byte> bytes) {

    // Cap'n Proto requires word-aligned slices (8-byte boundary)
    if (bytes.size() % sizeof(capnp::word) != 0) {
        return ws.close(1002, "Message size must be a multiple of 8 bytes");
    }

    kj::ArrayPtr<const capnp::word> words(reinterpret_cast<const capnp::word*>(bytes.begin()), bytes.size() / sizeof(capnp::word));

    try {
        capnp::FlatArrayMessageReader reader(words);
        auto stratum_msg = reader.getRoot<stratum::capnp::StratumMessage>();

        switch (stratum_msg.which()) {
            case stratum::capnp::StratumMessage::REGISTER_REQUEST:
                return handleRegister(ws, session, stratum_msg.getRegisterRequest());
            case stratum::capnp::StratumMessage::SUBMIT_SHARE:
                return handleSubmitShare(ws, session, stratum_msg.getSubmitShare());
            default:
                // Ignore unhandled messages for forward compatibility
                return kj::READY_NOW;
        }
    } catch (const kj::Exception&) {
        return ws.close(1002, "Malformed Cap'n Proto message");
    }
}

kj::Promise<void> StratumWsServer::handleRegister(
    kj::WebSocket& ws,
    std::shared_ptr<WsClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    session->user_identity = req.getUserIdentity().cStr();
    session->nominal_hash_rate = req.getNominalHashRate();
    session->vendor = req.getVendor().cStr();

    // Construct RegisterResponse conforming to bip-stratum-local
    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initRegisterResponse();

    resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
    resp.setReason("Stratum Local WebSocket Server v0.1.0");
    resp.setSessionId(session->session_id);
    resp.setScriptSigBody(capnp::Data::Reader(session->script_sig_body.data(), session->script_sig_body.size()));
    resp.setInitialTarget(capnp::Data::Reader(session->target.data(), session->target.size()));
    resp.setMaxScriptSigLen(100);

    auto flat = capnp::messageToFlatArray(msg);
    auto send_resp = ws.send(flat.asBytes()).attach(kj::mv(flat));

    // Deliver cached candidate template immediately upon registration
    std::vector<uint8_t> current_job;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        current_job = m_current_job;
    }
    if (!current_job.empty()) {
        return send_resp.then([&ws, job = std::move(current_job)]() mutable {
            kj::ArrayPtr<const kj::byte> slice(reinterpret_cast<const kj::byte*>(job.data()), job.size());
            return ws.send(slice).attach(kj::mv(job));
        });
    }

    return send_resp;
}

kj::Promise<void> StratumWsServer::handleSubmitShare(
    kj::WebSocket& ws,
    std::shared_ptr<WsClientSession> session,
    const stratum::capnp::SubmitShare::Reader& share) {

    bool accepted = true;
    bool block_found = false;
    if (m_share_callback) {
        accepted = m_share_callback(share, session);
        block_found = accepted;
    }

    // Reconstruct response
    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initShareResponse();

    resp.setShareId(share.getShareId());
    resp.setJobId(share.getJobId());
    resp.setStatus(accepted ? stratum::capnp::ShareStatus::ACCEPTED : stratum::capnp::ShareStatus::LOW_DIFFICULTY);
    resp.setReason(accepted ? "valid-share" : "low-difficulty");
    resp.setBlockFound(block_found);

    auto flat = capnp::messageToFlatArray(msg);
    return ws.send(flat.asBytes()).attach(kj::mv(flat));
}

void StratumWsServer::setCurrentJob(std::vector<uint8_t> job_bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = std::move(job_bytes);
}

std::vector<uint8_t> StratumWsServer::getCurrentJob() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current_job;
}

void StratumWsServer::queueBroadcast(std::vector<uint8_t> job_bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = job_bytes;
    m_pending_broadcasts.push_back(std::move(job_bytes));
}

void StratumWsServer::processPendingBroadcasts() {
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
            if (session->ws != nullptr) {
                kj::ArrayPtr<const kj::byte> slice(reinterpret_cast<const kj::byte*>(job.data()), job.size());
                session->ws->send(slice).detach([](kj::Exception&&) {});
            }
        }
    }
}

kj::Promise<void> StratumWsServer::broadcastMiningJob(const std::vector<uint8_t>& serialized_capnp_job) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = serialized_capnp_job;

    kj::Vector<kj::Promise<void>> sends;
    for (auto& [sid, session] : m_sessions) {
        (void)sid;
        if (session->ws != nullptr) {
            kj::ArrayPtr<const kj::byte> slice(reinterpret_cast<const kj::byte*>(serialized_capnp_job.data()), serialized_capnp_job.size());
            sends.add(session->ws->send(slice));
        }
    }
    return kj::joinPromises(sends.releaseAsArray());
}

size_t StratumWsServer::activeClientCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessions.size();
}

std::string StratumWsServer::generatePrometheusMetrics() const {
    size_t count = activeClientCount();
    std::ostringstream oss;
    oss << "# HELP stratum_local_connected_clients Number of active connected WebSocket miners\n"
        << "# TYPE stratum_local_connected_clients gauge\n"
        << "stratum_local_connected_clients " << count << "\n"
        << "# HELP stratum_ws_connected_clients Number of active connected WebSocket miners (deprecated alias)\n"
        << "# TYPE stratum_ws_connected_clients gauge\n"
        << "stratum_ws_connected_clients " << count << "\n";
    return oss.str();
}

} // namespace stratum_local
