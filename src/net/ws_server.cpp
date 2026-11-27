#include "stratum-local/ws_server.h"
#include "stratum-local/message_validator.h"

#include <capnp/serialize.h>
#include <kj/debug.h>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <cctype>

namespace stratum_local {

StratumWsServer::StratumWsServer(uint16_t port, bool accept_shares, std::vector<std::string> allowed_origins)
    : m_port(port),
      m_accept_shares(accept_shares),
      m_allowed_origins(std::move(allowed_origins)),
      m_hdr_sec_websocket_protocol(m_header_table_builder.add("Sec-WebSocket-Protocol")),
      m_hdr_origin(m_header_table_builder.add("Origin")),
      m_hdr_access_control_allow_origin(m_header_table_builder.add("Access-Control-Allow-Origin")),
      m_hdr_access_control_allow_methods(m_header_table_builder.add("Access-Control-Allow-Methods")),
      m_hdr_access_control_allow_headers(m_header_table_builder.add("Access-Control-Allow-Headers")),
      m_header_table(m_header_table_builder.build()) {}

StratumWsServer::~StratumWsServer() = default;

bool StratumWsServer::isOriginAllowed(kj::StringPtr origin_ptr, const std::vector<std::string>& allowed_origins) {
    if (origin_ptr == nullptr || origin_ptr.size() == 0) {
        return true; // No Origin header (CLI, curl, native tools) -> Allowed
    }

    std::string origin(origin_ptr.cStr(), origin_ptr.size());

    // Extract scheme: "http://" or "https://"
    std::string_view host_port;
    if (origin.starts_with("http://")) {
        host_port = std::string_view(origin).substr(7);
    } else if (origin.starts_with("https://")) {
        host_port = std::string_view(origin).substr(8);
    } else {
        return false;
    }

    // Extract host (handle IPv6 bracket notation [::1] and optional port)
    std::string_view host;
    if (host_port.starts_with("[")) {
        size_t close_bracket = host_port.find(']');
        if (close_bracket == std::string_view::npos) {
            return false;
        }
        host = host_port.substr(0, close_bracket + 1);
    } else {
        size_t colon_pos = host_port.find(':');
        if (colon_pos != std::string_view::npos) {
            host = host_port.substr(0, colon_pos);
        } else {
            size_t slash_pos = host_port.find('/');
            if (slash_pos != std::string_view::npos) {
                host = host_port.substr(0, slash_pos);
            } else {
                host = host_port;
            }
        }
    }

    std::string host_lower(host);
    std::transform(host_lower.begin(), host_lower.end(), host_lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });

    // 1. Loopback addresses
    if (host_lower == "localhost" || host_lower == "127.0.0.1" || host_lower == "[::1]") {
        return true;
    }

    // 2. Local mDNS domains
    if (host_lower == "local" || host_lower.ends_with(".local")) {
        return true;
    }

    // 3. User-configured allowed origins
    for (const auto& allowed : allowed_origins) {
        if (allowed.empty()) continue;
        if (allowed == "*") return true;

        std::string allowed_lower = allowed;
        std::transform(allowed_lower.begin(), allowed_lower.end(), allowed_lower.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });

        if (origin == allowed || host_lower == allowed_lower) {
            return true;
        }

        if (allowed_lower.starts_with("*.")) {
            std::string suffix = allowed_lower.substr(1);
            if (host_lower.ends_with(suffix)) {
                return true;
            }
        } else if (allowed_lower.starts_with(".")) {
            if (host_lower.ends_with(allowed_lower)) {
                return true;
            }
        } else {
            if (host_lower.ends_with("." + allowed_lower)) {
                return true;
            }
        }
    }

    return false;
}

namespace {

bool has_subprotocol_token(std::string_view header_val, std::string_view target_token) {
    size_t start = 0;
    while (start < header_val.size()) {
        size_t comma = header_val.find(',', start);
        std::string_view token = (comma == std::string_view::npos)
            ? header_val.substr(start)
            : header_val.substr(start, comma - start);
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front()))) {
            token.remove_prefix(1);
        }
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back()))) {
            token.remove_suffix(1);
        }
        if (token == target_token) {
            return true;
        }
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return false;
}

} // anonymous namespace

kj::Promise<void> StratumWsServer::request(
    kj::HttpMethod method,
    kj::StringPtr url,
    const kj::HttpHeaders& headers,
    kj::AsyncInputStream& /*requestBody*/,
    Response& response) {

    // 1. Handle WebSocket Upgrade Handshakes
    if (headers.isWebSocket()) {
        auto origin = headers.get(m_hdr_origin);
        auto subprotocol = headers.get(m_hdr_sec_websocket_protocol);

        // Enforce CSWSH Origin validation uniformly across ALL WebSocket routes
        // (JSON and binary Cap'n Proto alike). Native clients without an Origin
        // header pass through; browser origins must match loopback, .local, or
        // the configured --allowed-origins whitelist.
        KJ_IF_MAYBE(orig, origin) {
            if (!isOriginAllowed(*orig, m_allowed_origins)) {
                return response.sendError(
                    403, "Forbidden: Cross-Site WebSocket Hijacking (CSWSH) protection rejected Origin", *m_header_table);
            }
        }

        auto first_subprotocol_token = [](std::string_view header_val) -> std::string {
            size_t comma = header_val.find(',');
            std::string_view token = (comma == std::string_view::npos) ? header_val : header_val.substr(0, comma);
            while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front()))) {
                token.remove_prefix(1);
            }
            while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back()))) {
                token.remove_suffix(1);
            }
            return std::string(token);
        };

        if (url == "/ws/json") {
            // The URL path /ws/json defines JSON streaming intent; Sec-WebSocket-Protocol header is optional.
            // Per RFC 6455 §4.2.2, only echo a single selected subprotocol if the client sent one.
            // Keep selected_protocol alive until acceptWebSocket() consumes resp_headers.
            std::string selected_protocol;
            kj::HttpHeaders resp_headers(*m_header_table);
            KJ_IF_MAYBE(proto, subprotocol) {
                selected_protocol = first_subprotocol_token(std::string_view(proto->cStr(), proto->size()));
                if (!selected_protocol.empty()) {
                    resp_headers.set(m_hdr_sec_websocket_protocol, selected_protocol);
                }
            }
            auto ws = response.acceptWebSocket(resp_headers);
            return acceptSession(kj::mv(ws), SessionType::JSON);
        }

        if (url == "/ws/capnp" || url == "/ws") {
            // Canonical BIP Appendix A.4 subprotocol is strictly "stratum-local".
            // Per RFC 6455 §4.2.2, only include Sec-WebSocket-Protocol in the 101 response
            // when the client actually requested it.
            kj::HttpHeaders resp_headers(*m_header_table);
            KJ_IF_MAYBE(proto, subprotocol) {
                std::string_view sv(proto->cStr(), proto->size());
                if (!has_subprotocol_token(sv, "stratum-local")) {
                    return response.sendError(400, "Bad Request: Sec-WebSocket-Protocol stratum-local required", *m_header_table);
                }
                resp_headers.set(m_hdr_sec_websocket_protocol, "stratum-local");
            }
            auto ws = response.acceptWebSocket(resp_headers);
            return acceptSession(kj::mv(ws), SessionType::CAPNP);
        }

        if (url == "/" || url == "") {
            KJ_IF_MAYBE(proto, subprotocol) {
                std::string_view sv(proto->cStr(), proto->size());
                const char* json_proto = nullptr;
                if (has_subprotocol_token(sv, "stratum-local-json")) {
                    json_proto = "stratum-local-json";
                } else if (has_subprotocol_token(sv, "stratum-local.json.v1")) {
                    json_proto = "stratum-local.json.v1";
                } else if (has_subprotocol_token(sv, "json")) {
                    json_proto = "json";
                }
                if (json_proto != nullptr) {
                    kj::HttpHeaders resp_headers(*m_header_table);
                    resp_headers.set(m_hdr_sec_websocket_protocol, json_proto);
                    auto ws = response.acceptWebSocket(resp_headers);
                    return acceptSession(kj::mv(ws), SessionType::JSON);
                }
                if (has_subprotocol_token(sv, "stratum-local")) {
                    kj::HttpHeaders resp_headers(*m_header_table);
                    resp_headers.set(m_hdr_sec_websocket_protocol, "stratum-local");
                    auto ws = response.acceptWebSocket(resp_headers);
                    return acceptSession(kj::mv(ws), SessionType::CAPNP);
                }
                return response.sendError(400, "Bad Request: Unsupported Sec-WebSocket-Protocol", *m_header_table);
            }

            // Default to canonical binary Cap'n Proto when no subprotocol specified on root.
            // Per RFC 6455 §4.2.2, omit Sec-WebSocket-Protocol when the client did not send one.
            kj::HttpHeaders resp_headers(*m_header_table);
            auto ws = response.acceptWebSocket(resp_headers);
            return acceptSession(kj::mv(ws), SessionType::CAPNP);
        }

        return response.sendError(404, "Not Found: Invalid WebSocket endpoint", *m_header_table);
    }

    // 2. CORS Preflight (OPTIONS)
    if (method == kj::HttpMethod::OPTIONS) {
        kj::HttpHeaders resp_headers(*m_header_table);
        resp_headers.set(m_hdr_access_control_allow_origin, "*");
        resp_headers.set(m_hdr_access_control_allow_methods, "GET, OPTIONS");
        resp_headers.set(m_hdr_access_control_allow_headers, "*");
        auto out = response.send(204, "No Content", resp_headers, static_cast<uint64_t>(0));
        return kj::READY_NOW;
    }

    // 3. HTTP GET Routes
    if (method == kj::HttpMethod::GET) {
        // A. Candidate Block Template REST Polling (/job.json)
        if (url == "/job.json" || url.startsWith("/job.json?")) {
            std::string job_json;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                job_json = m_current_job_json;
            }
            if (job_json.empty()) {
                job_json = "{}";
            }

            kj::HttpHeaders resp_headers(*m_header_table);
            resp_headers.set(kj::HttpHeaderId::CONTENT_TYPE, "application/json");
            resp_headers.set(m_hdr_access_control_allow_origin, "*");
            auto out = response.send(200, "OK", resp_headers, static_cast<uint64_t>(job_json.size()));
            auto slice = kj::arrayPtr(job_json.data(), job_json.size());
            return out->write(slice.begin(), slice.size()).attach(kj::mv(out), kj::mv(job_json));
        }

        // B. Prometheus Observability Metrics (/metrics)
        if (url == "/metrics" || url.startsWith("/metrics?")) {
            std::string metrics = generatePrometheusMetrics();
            kj::HttpHeaders resp_headers(*m_header_table);
            resp_headers.set(kj::HttpHeaderId::CONTENT_TYPE, "text/plain; version=0.0.4");
            auto out = response.send(200, "OK", resp_headers, static_cast<uint64_t>(metrics.size()));
            auto slice = kj::arrayPtr(metrics.data(), metrics.size());
            return out->write(slice.begin(), slice.size()).attach(kj::mv(out), kj::mv(metrics));
        }

        // C. Service Status (/ or /status)
        if (url == "/" || url == "/status") {
            ServerTelemetryStats stats;
            StatsProvider provider;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                provider = m_stats_provider;
            }

            if (provider) {
                stats = provider();
            } else {
                stats.active_ws_clients = activeClientCount();
                stats.active_capnp_clients = activeCapnpClientCount();
                stats.active_json_clients = activeJsonClientCount();
                stats.active_miners = stats.active_ws_clients;
            }

            std::ostringstream json;
            json << "{\n"
                 << "  \"service\": \"sl-server\",\n"
                 << "  \"version\": \"0.1.0\",\n"
                 << "  \"protocol\": \"stratum-local\",\n"
                 << "  \"json_protocol\": \"stratum-local-json\",\n"
                 << "  \"active_miners\": " << stats.active_miners << ",\n"
                 << "  \"active_tcp_clients\": " << stats.active_tcp_clients << ",\n"
                 << "  \"active_ws_clients\": " << stats.active_ws_clients << ",\n"
                 << "  \"active_capnp_clients\": " << stats.active_capnp_clients << ",\n"
                 << "  \"active_json_clients\": " << stats.active_json_clients << ",\n"
                 << "  \"active_clients\": " << stats.active_miners << ",\n"
                 << "  \"estimated_hashrate\": \"" << stratum_local::format_hashrate(stats.estimated_hashrate_h_s) << "\",\n"
                 << "  \"estimated_hashrate_h_s\": " << static_cast<uint64_t>(stats.estimated_hashrate_h_s) << ",\n"
                 << "  \"shares_accepted\": " << stats.total_shares_accepted << ",\n"
                 << "  \"shares_rejected\": " << stats.total_shares_rejected << ",\n"
                 << "  \"tip_height\": " << stats.tip_height << ",\n"
                 << "  \"accept_shares\": " << (m_accept_shares ? "true" : "false") << "\n"
                 << "}\n";
            std::string json_str = json.str();

            kj::HttpHeaders resp_headers(*m_header_table);
            resp_headers.set(kj::HttpHeaderId::CONTENT_TYPE, "application/json");
            resp_headers.set(m_hdr_access_control_allow_origin, "*");
            auto out = response.send(200, "OK", resp_headers, static_cast<uint64_t>(json_str.size()));
            auto slice = kj::arrayPtr(json_str.data(), json_str.size());
            return out->write(slice.begin(), slice.size()).attach(kj::mv(out), kj::mv(json_str));
        }

        return response.sendError(404, "Not Found", *m_header_table);
    }

    return response.sendError(405, "Method Not Allowed", *m_header_table);
}

kj::Promise<void> StratumWsServer::acceptSession(kj::Own<kj::WebSocket> ws, SessionType type) {
    uint64_t client_num = m_next_client_id.fetch_add(1);
    auto session = std::make_shared<WsClientSession>();
    session->session_id = static_cast<uint32_t>(client_num);
    session->type = type;

    std::fill(session->target.begin(), session->target.end(), 0x00);
    session->target[30] = 0x01; // Initial share target

    uint32_t sid = session->session_id;
    std::shared_ptr<const std::string> initial_job_json;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions[sid] = session;
        if (type == SessionType::JSON) {
            initial_job_json = m_current_job_json_ptr;
        }
    }

    auto promise = handleConnection(kj::mv(ws), sid);

    if (initial_job_json) {
        OutboundWsMessage msg;
        msg.is_json = true;
        msg.text = initial_job_json;
        enqueueMessage(session, std::move(msg), false);
    }

    return promise;
}

kj::Promise<void> StratumWsServer::enqueueMessage(
    const std::shared_ptr<WsClientSession>& session,
    OutboundWsMessage msg,
    bool want_promise) {

    if (session->ws == nullptr || session->is_closed) {
        return kj::READY_NOW;
    }

    auto next_step = session->outbound_chain.then([this, session, msg = std::move(msg)]() mutable -> kj::Promise<void> {
        if (session->ws == nullptr || session->is_closed) {
            return kj::READY_NOW;
        }

        if (msg.is_json && msg.text) {
            kj::ArrayPtr<const char> slice(msg.text->data(), msg.text->size());
            return session->ws->send(slice).attach(std::move(msg.text));
        } else if (!msg.is_json && msg.binary) {
            kj::ArrayPtr<const kj::byte> slice(reinterpret_cast<const kj::byte*>(msg.binary->data()), msg.binary->size());
            return session->ws->send(slice).attach(std::move(msg.binary));
        }

        return kj::READY_NOW;
    }).catch_([session](kj::Exception&&) {
        session->is_closed = true;
    });

    if (want_promise) {
        auto forked = next_step.fork();
        session->outbound_chain = forked.addBranch().eagerlyEvaluate(nullptr);
        return forked.addBranch();
    } else {
        session->outbound_chain = next_step.eagerlyEvaluate(nullptr);
        return kj::READY_NOW;
    }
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
            return ws->receive(MAX_WS_JSON_FRAME_SIZE).then([this](kj::WebSocket::Message msg) mutable -> kj::Promise<void> {
                if (session->is_closed) return kj::READY_NOW;
                if (msg.is<kj::Array<kj::byte>>()) {
                    if (session->type == SessionType::CAPNP) {
                        auto& array = msg.get<kj::Array<kj::byte>>();
                        return server->dispatchBinaryMessage(*ws, session, array.asPtr()).then([this]() {
                            return session->is_closed ? kj::READY_NOW : loop();
                        });
                    } else {
                        session->is_closed = true;
                        return ws->close(1003, "Binary frames unsupported on JSON endpoint; connect to /ws/capnp");
                    }
                } else if (msg.is<kj::String>()) {
                    if (session->type == SessionType::JSON) {
                        auto& text = msg.get<kj::String>();
                        return server->dispatchJsonMessage(*ws, session, text).then([this]() {
                            return session->is_closed ? kj::READY_NOW : loop();
                        });
                    } else {
                        session->is_closed = true;
                        return ws->close(1003, "Text frames unsupported on binary endpoint; use binary Cap'n Proto frames or connect to /ws/json");
                    }
                } else if (msg.is<kj::WebSocket::Close>()) {
                    return kj::READY_NOW;
                }
                return kj::READY_NOW;
            });
        }
    };

    auto state = kj::heap<ConnectionState>(ConnectionState{kj::mv(ws), session_id, session, this});
    auto loop_promise = state->loop();
    return loop_promise.then([session]() {
        session->is_closed = true;
        return kj::mv(session->outbound_chain);
    }).catch_([session](kj::Exception&&) {
        session->is_closed = true;
        return kj::mv(session->outbound_chain);
    }).then([this, session, session_id]() {
        session->ws = nullptr;
        session->outbound_chain = kj::READY_NOW;
        if (session->prefix_alloc) {
            m_slicer.release(*session->prefix_alloc);
            session->prefix_alloc.reset();
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    }).catch_([this, session, session_id](kj::Exception&&) {
        session->ws = nullptr;
        session->outbound_chain = kj::READY_NOW;
        if (session->prefix_alloc) {
            m_slicer.release(*session->prefix_alloc);
            session->prefix_alloc.reset();
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    }).attach(kj::mv(state));
}

kj::Promise<void> StratumWsServer::dispatchBinaryMessage(
    kj::WebSocket& ws,
    std::shared_ptr<WsClientSession> session,
    kj::ArrayPtr<const kj::byte> bytes) {

    if (bytes.size() == 0 || bytes.size() > MAX_FRAME_SIZE) {
        session->is_closed = true;
        return ws.close(1009, "Binary frame exceeds 1 MiB ceiling");
    }
    if (bytes.size() % sizeof(capnp::word) != 0) {
        session->is_closed = true;
        return ws.close(1002, "Message size must be a multiple of 8 bytes");
    }

    kj::ArrayPtr<const capnp::word> words(reinterpret_cast<const capnp::word*>(bytes.begin()), bytes.size() / sizeof(capnp::word));

    std::string val_err;
    if (!MessageValidator::validateSingleSegmentWords(words, val_err)) {
        SL_LOG_WARN("[CLIENT DISPATCH] Closing WS conn=" << session->session_id
                    << " on invalid binary frame: " << val_err);
        session->is_closed = true;
        return ws.close(1003, val_err.c_str());
    }

    capnp::FlatArrayMessageReader reader(words);
    stratum::capnp::StratumMessage::Reader stratum_msg;
    if (!MessageValidator::validateReader(reader, stratum_msg, val_err)) {
        SL_LOG_WARN("[CLIENT DISPATCH] Invalid message from conn=" << session->session_id << ": " << val_err);
        session->is_closed = true;
        return ws.close(1003, val_err.c_str());
    }

    switch (stratum_msg.which()) {
        case stratum::capnp::StratumMessage::REGISTER_REQUEST:
            return handleRegister(ws, session, stratum_msg.getRegisterRequest());
        case stratum::capnp::StratumMessage::SUBMIT_SHARE:
            if (!m_accept_shares) {
                session->is_closed = true;
                return ws.close(1008, "Share submissions disabled");
            }
            return handleSubmitShare(ws, session, stratum_msg.getSubmitShare());
        default:
            SL_LOG_WARN("[CLIENT DISPATCH] Closing WS conn=" << session->session_id
                        << " on unexpected binary message type");
            session->is_closed = true;
            return ws.close(1003, "Unexpected message type from client");
    }
}

kj::Promise<void> StratumWsServer::dispatchJsonMessage(
    kj::WebSocket& ws,
    std::shared_ptr<WsClientSession> session,
    kj::StringPtr text) {

    const uint32_t initial_words = static_cast<uint32_t>(
        std::max<size_t>(1024, (text.size() / 16) + 64));
    ::capnp::MallocMessageBuilder msgBuilder(initial_words);
    auto root = msgBuilder.initRoot<stratum::capnp::StratumMessage>();

    try {
        m_json_transcoder.decodeMessage(kj::arrayPtr(text.cStr(), text.size()), root);
    } catch (const kj::Exception&) {
        session->is_closed = true;
        return ws.close(1007, "Invalid JSON StratumMessage payload");
    }

    std::string val_err;
    if (!MessageValidator::validateMessage(root.asReader(), val_err)) {
        SL_LOG_WARN("[CLIENT DISPATCH] Closing WS conn=" << session->session_id
                    << " on invalid JSON message: " << val_err);
        session->is_closed = true;
        return ws.close(1003, val_err.c_str());
    }

    switch (root.asReader().which()) {
        case stratum::capnp::StratumMessage::REGISTER_REQUEST:
            return handleRegisterJson(ws, session, root.asReader().getRegisterRequest());
        case stratum::capnp::StratumMessage::SUBMIT_SHARE:
            if (!m_accept_shares) {
                session->is_closed = true;
                return ws.close(1008, "Share submissions disabled; use binary transport or enable acceptshares");
            }
            return handleSubmitShareJson(ws, session, root.asReader().getSubmitShare());
        default:
            SL_LOG_WARN("[CLIENT DISPATCH] Closing WS conn=" << session->session_id
                        << " on unexpected JSON message type");
            session->is_closed = true;
            return ws.close(1003, "Unexpected message type from client");
    }
}

kj::Promise<void> StratumWsServer::handleRegister(
    kj::WebSocket& ws,
    std::shared_ptr<WsClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    if (session->registered) {
        SL_LOG_WARN("[CLIENT REGISTER] Closing WS conn=" << session->session_id
                    << " on duplicate RegisterRequest");
        session->is_closed = true;
        return ws.close(1002, "Duplicate RegisterRequest");
    }

    ValidatedRegisterRequest vreq;
    std::string val_err;
    MessageValidator::validateRegisterRequest(req, vreq, val_err);
    session->user_identity = std::move(vreq.user_identity);
    session->nominal_hash_rate = vreq.nominal_hash_rate;
    session->user_agent = std::move(vreq.user_agent);

    if (!session->prefix_alloc.has_value()) {
        if (auto alloc = m_slicer.allocate()) {
            session->prefix_alloc = *alloc;
            session->session_extranonce = alloc->session_extranonce;
        } else {
            session->session_extranonce.clear();
        }
    }

    if (!session->prefix_alloc.has_value() || session->session_extranonce.empty()) {
        SL_LOG_WARN("[CLIENT REGISTER REJECT] WS conn=" << session->session_id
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

        auto flat = capnp::messageToFlatArray(msg);
        auto bytes_vec = makeJobBuffer(std::vector<uint8_t>(
            reinterpret_cast<const uint8_t*>(flat.asBytes().begin()),
            reinterpret_cast<const uint8_t*>(flat.asBytes().end())));
        OutboundWsMessage out_resp;
        out_resp.is_json = false;
        out_resp.binary = bytes_vec;
        return enqueueMessage(session, std::move(out_resp), true).then([&ws, session]() {
            session->is_closed = true;
            return ws.close(1008, "extranonce-exhausted");
        });
    }

    session->registered = true;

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
    resp.setRejectReason("");

    auto flat = capnp::messageToFlatArray(msg);
    auto bytes_vec = makeJobBuffer(std::vector<uint8_t>(
        reinterpret_cast<const uint8_t*>(flat.asBytes().begin()),
        reinterpret_cast<const uint8_t*>(flat.asBytes().end())
    ));
    OutboundWsMessage out_resp;
    out_resp.is_json = false;
    out_resp.binary = bytes_vec;
    enqueueMessage(session, std::move(out_resp), false);

    if (session->nominal_hash_rate > 0) {
        capnp::MallocMessageBuilder target_msg;
        auto target_root = target_msg.initRoot<stratum::capnp::StratumMessage>();
        auto set_target = target_root.initSetTarget();
        set_target.setTarget(capnp::Data::Reader(session->target.data(), session->target.size()));

        auto target_flat = capnp::messageToFlatArray(target_msg);
        auto target_bytes = makeJobBuffer(std::vector<uint8_t>(
            reinterpret_cast<const uint8_t*>(target_flat.asBytes().begin()),
            reinterpret_cast<const uint8_t*>(target_flat.asBytes().end())
        ));
        OutboundWsMessage out_target;
        out_target.is_json = false;
        out_target.binary = target_bytes;
        enqueueMessage(session, std::move(out_target), false);
    }

    JobBuffer current_job;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        current_job = m_current_job;
    }
    if (current_job && !current_job->empty()) {
        OutboundWsMessage out_job;
        out_job.is_json = false;
        out_job.binary = std::move(current_job);
        enqueueMessage(session, std::move(out_job), false);
    }

    return kj::READY_NOW;
}

kj::Promise<void> StratumWsServer::handleRegisterJson(
    kj::WebSocket& ws,
    std::shared_ptr<WsClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    if (session->registered) {
        SL_LOG_WARN("[CLIENT REGISTER] Closing JSON WS conn=" << session->session_id
                    << " on duplicate RegisterRequest");
        session->is_closed = true;
        return ws.close(1002, "Duplicate RegisterRequest");
    }

    ValidatedRegisterRequest vreq;
    std::string val_err;
    MessageValidator::validateRegisterRequest(req, vreq, val_err);
    session->user_identity = std::move(vreq.user_identity);
    session->nominal_hash_rate = vreq.nominal_hash_rate;
    session->user_agent = std::move(vreq.user_agent);

    if (!session->prefix_alloc.has_value()) {
        if (auto alloc = m_slicer.allocate()) {
            session->prefix_alloc = *alloc;
            session->session_extranonce = alloc->session_extranonce;
        } else {
            session->session_extranonce.clear();
        }
    }

    if (!session->prefix_alloc.has_value() || session->session_extranonce.empty()) {
        SL_LOG_WARN("[CLIENT REGISTER REJECT] JSON WS conn=" << session->session_id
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

        kj::String base_json = m_json_transcoder.encodeMessage(root.asReader());
        std::string enriched_json = m_meta_enricher.enrichMessage(
            root.asReader(), std::string(base_json.cStr(), base_json.size()));
        OutboundWsMessage out_resp;
        out_resp.is_json = true;
        out_resp.text = std::make_shared<const std::string>(std::move(enriched_json));
        return enqueueMessage(session, std::move(out_resp), true).then([&ws, session]() {
            session->is_closed = true;
            return ws.close(1008, "extranonce-exhausted");
        });
    }

    session->registered = true;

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
    resp.setRejectReason("");

    kj::String base_json = m_json_transcoder.encodeMessage(root.asReader());
    std::string enriched_json = m_meta_enricher.enrichMessage(root.asReader(), std::string(base_json.cStr(), base_json.size()));

    OutboundWsMessage out_resp;
    out_resp.is_json = true;
    out_resp.text = std::make_shared<const std::string>(std::move(enriched_json));
    enqueueMessage(session, std::move(out_resp), false);

    if (session->nominal_hash_rate > 0) {
        capnp::MallocMessageBuilder target_msg;
        auto target_root = target_msg.initRoot<stratum::capnp::StratumMessage>();
        auto set_target = target_root.initSetTarget();
        set_target.setTarget(capnp::Data::Reader(session->target.data(), session->target.size()));

        kj::String base_target_json = m_json_transcoder.encodeMessage(target_root.asReader());
        std::string enriched_target_json = m_meta_enricher.enrichMessage(target_root.asReader(), std::string(base_target_json.cStr(), base_target_json.size()));

        OutboundWsMessage out_target;
        out_target.is_json = true;
        out_target.text = std::make_shared<const std::string>(std::move(enriched_target_json));
        enqueueMessage(session, std::move(out_target), false);
    }

    return kj::READY_NOW;
}

kj::Promise<void> StratumWsServer::handleSubmitShare(
    kj::WebSocket& /*ws*/,
    std::shared_ptr<WsClientSession> session,
    const stratum::capnp::SubmitShare::Reader& share) {

    stratum::capnp::ShareStatus status = stratum::capnp::ShareStatus::REJECTED;
    std::string reason = "x-shares-not-supported";
    bool block_found = false;

    if (!session || !session->registered) {
        reason = "invalid-session";
    } else if (m_share_callback) {
        auto res = m_share_callback(share, session);
        status = res.status;
        reason = res.reason;
        block_found = res.block_found;
    }

    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initShareResponse();

    resp.setShareId(share.getShareId());
    resp.setJobId(share.getJobId());
    resp.setStatus(status);
    resp.setBlockFound(block_found);
    if (!reason.empty()) {
        resp.setReason(reason);
    }

    auto flat = capnp::messageToFlatArray(msg);
    auto bytes_vec = makeJobBuffer(std::vector<uint8_t>(
        reinterpret_cast<const uint8_t*>(flat.asBytes().begin()),
        reinterpret_cast<const uint8_t*>(flat.asBytes().end())
    ));
    OutboundWsMessage out_resp;
    out_resp.is_json = false;
    out_resp.binary = bytes_vec;
    enqueueMessage(session, std::move(out_resp), false);
    return kj::READY_NOW;
}

kj::Promise<void> StratumWsServer::handleSubmitShareJson(
    kj::WebSocket& /*ws*/,
    std::shared_ptr<WsClientSession> session,
    const stratum::capnp::SubmitShare::Reader& share) {

    stratum::capnp::ShareStatus status = stratum::capnp::ShareStatus::REJECTED;
    std::string reason = "x-shares-not-supported";
    bool block_found = false;
    std::string share_hash_rpc;

    if (!session || !session->registered) {
        reason = "invalid-session";
    } else if (m_share_callback) {
        auto res = m_share_callback(share, session);
        status = res.status;
        reason = res.reason;
        block_found = res.block_found;
        share_hash_rpc = res.share_hash_rpc;
    }

    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initShareResponse();

    resp.setShareId(share.getShareId());
    resp.setJobId(share.getJobId());
    resp.setStatus(status);
    resp.setBlockFound(block_found);
    if (!reason.empty()) {
        resp.setReason(reason);
    }

    kj::String base_json = m_json_transcoder.encodeMessage(root.asReader());
    std::string enriched_json = m_meta_enricher.enrichShareResponseJson(
        resp,
        std::string(base_json.cStr(), base_json.size()),
        share_hash_rpc
    );

    OutboundWsMessage out_resp;
    out_resp.is_json = true;
    out_resp.text = std::make_shared<const std::string>(std::move(enriched_json));
    enqueueMessage(session, std::move(out_resp), false);
    return kj::READY_NOW;
}

void StratumWsServer::setCurrentJob(JobBuffer job) {
    if (job->size() > MAX_FRAME_SIZE) {
        SL_LOG_ERROR("[JOB] Refusing to set MiningJob over WebSocket: payload exceeds 1 MiB ceiling (" << job->size() << " bytes)");
        return;
    }

    std::shared_ptr<const std::string> enriched_ptr;
    if (job->size() % sizeof(capnp::word) == 0 && !job->empty()) {
        kj::ArrayPtr<const capnp::word> words(
            reinterpret_cast<const capnp::word*>(job->data()),
            job->size() / sizeof(capnp::word)
        );
        try {
            capnp::FlatArrayMessageReader reader(words);
            auto stratum_msg = reader.getRoot<stratum::capnp::StratumMessage>();
            if (stratum_msg.isMiningJob()) {
                kj::String base_json = m_json_transcoder.encodeMessage(stratum_msg);
                std::string enriched = m_meta_enricher.enrichMiningJobJson(
                    stratum_msg.getMiningJob(),
                    std::string(base_json.cStr(), base_json.size())
                );
                enriched_ptr = std::make_shared<const std::string>(std::move(enriched));
            }
        } catch (...) {}
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = std::move(job);
    if (enriched_ptr) {
        m_current_job_json = *enriched_ptr;
        m_current_job_json_ptr = std::move(enriched_ptr);
    }
}

void StratumWsServer::setCurrentJobJson(std::string job_json) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job_json = std::move(job_json);
    m_current_job_json_ptr = std::make_shared<const std::string>(m_current_job_json);
}

std::string StratumWsServer::getCurrentJobJson() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current_job_json;
}

void StratumWsServer::queueBroadcast(JobBuffer capnp_shared) {
    if (capnp_shared->size() > MAX_FRAME_SIZE) {
        SL_LOG_ERROR("[JOB] Refusing to broadcast MiningJob over WebSocket: payload exceeds 1 MiB ceiling (" << capnp_shared->size() << " bytes)");
        return;
    }

    std::shared_ptr<const std::string> enriched_ptr;
    if (capnp_shared->size() % sizeof(capnp::word) == 0 && !capnp_shared->empty()) {
        kj::ArrayPtr<const capnp::word> words(
            reinterpret_cast<const capnp::word*>(capnp_shared->data()),
            capnp_shared->size() / sizeof(capnp::word)
        );
        try {
            capnp::FlatArrayMessageReader reader(words);
            auto stratum_msg = reader.getRoot<stratum::capnp::StratumMessage>();
            if (stratum_msg.isMiningJob()) {
                kj::String base_json = m_json_transcoder.encodeMessage(stratum_msg);
                std::string enriched = m_meta_enricher.enrichMiningJobJson(
                    stratum_msg.getMiningJob(),
                    std::string(base_json.cStr(), base_json.size())
                );
                enriched_ptr = std::make_shared<const std::string>(std::move(enriched));
            }
        } catch (...) {}
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = capnp_shared;
    m_pending_broadcasts.push_back(std::move(capnp_shared));
    if (enriched_ptr) {
        m_current_job_json = *enriched_ptr;
        m_current_job_json_ptr = enriched_ptr;
        m_pending_json_broadcasts.push_back(std::move(enriched_ptr));
    }
}

void StratumWsServer::processPendingBroadcasts() {
    std::vector<std::shared_ptr<const std::vector<uint8_t>>> pending_capnp;
    std::vector<std::shared_ptr<const std::string>> pending_json;
    std::vector<std::shared_ptr<WsClientSession>> sessions_snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pending_broadcasts.empty() && m_pending_json_broadcasts.empty()) return;
        pending_capnp = std::move(m_pending_broadcasts);
        m_pending_broadcasts.clear();
        pending_json = std::move(m_pending_json_broadcasts);
        m_pending_json_broadcasts.clear();

        sessions_snapshot.reserve(m_sessions.size());
        for (const auto& [sid, session] : m_sessions) {
            if (session->ws != nullptr && !session->is_closed) {
                sessions_snapshot.push_back(session);
            }
        }
    }

    for (const auto& session : sessions_snapshot) {
        if (session->ws == nullptr || session->is_closed) continue;
        if (session->type == SessionType::CAPNP) {
            for (const auto& job_ptr : pending_capnp) {
                OutboundWsMessage msg;
                msg.is_json = false;
                msg.binary = job_ptr;
                enqueueMessage(session, std::move(msg), false);
            }
        } else if (session->type == SessionType::JSON) {
            for (const auto& json_ptr : pending_json) {
                OutboundWsMessage msg;
                msg.is_json = true;
                msg.text = json_ptr;
                enqueueMessage(session, std::move(msg), false);
            }
        }
    }
}

kj::Promise<void> StratumWsServer::broadcastMiningJob(JobBuffer capnp_shared) {
    queueBroadcast(capnp_shared);
    std::shared_ptr<const std::string> json_shared;
    std::vector<std::shared_ptr<WsClientSession>> sessions_snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        json_shared = m_current_job_json_ptr;
        m_pending_broadcasts.clear();
        m_pending_json_broadcasts.clear();

        sessions_snapshot.reserve(m_sessions.size());
        for (const auto& [sid, session] : m_sessions) {
            if (session->ws != nullptr && !session->is_closed) {
                sessions_snapshot.push_back(session);
            }
        }
    }

    kj::Vector<kj::Promise<void>> sends;
    for (const auto& session : sessions_snapshot) {
        if (session->ws == nullptr || session->is_closed) continue;
        if (session->type == SessionType::CAPNP) {
            OutboundWsMessage msg;
            msg.is_json = false;
            msg.binary = capnp_shared;
            sends.add(enqueueMessage(session, std::move(msg), true));
        } else if (session->type == SessionType::JSON && json_shared) {
            OutboundWsMessage msg;
            msg.is_json = true;
            msg.text = json_shared;
            sends.add(enqueueMessage(session, std::move(msg), true));
        }
    }

    return kj::joinPromises(sends.releaseAsArray());
}

size_t StratumWsServer::activeClientCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessions.size();
}

size_t StratumWsServer::activeCapnpClientCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t count = 0;
    for (const auto& [id, s] : m_sessions) {
        (void)id;
        if (s->type == SessionType::CAPNP) count++;
    }
    return count;
}

size_t StratumWsServer::activeJsonClientCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t count = 0;
    for (const auto& [id, s] : m_sessions) {
        (void)id;
        if (s->type == SessionType::JSON) count++;
    }
    return count;
}

std::string StratumWsServer::generatePrometheusMetrics() const {
    ServerTelemetryStats stats;
    StatsProvider provider;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        provider = m_stats_provider;
    }

    if (provider) {
        stats = provider();
    } else {
        stats.active_ws_clients = activeClientCount();
        stats.active_capnp_clients = activeCapnpClientCount();
        stats.active_json_clients = activeJsonClientCount();
        stats.active_miners = stats.active_ws_clients;
    }

    std::ostringstream oss;
    oss << "# HELP stratum_local_connected_miners Total number of active connected miners across all transports\n"
        << "# TYPE stratum_local_connected_miners gauge\n"
        << "stratum_local_connected_miners " << stats.active_miners << "\n"
        << "# HELP stratum_local_connected_tcp_clients Number of active connected TCP miners\n"
        << "# TYPE stratum_local_connected_tcp_clients gauge\n"
        << "stratum_local_connected_tcp_clients " << stats.active_tcp_clients << "\n"
        << "# HELP stratum_local_connected_ws_clients Number of active connected WebSocket miners\n"
        << "# TYPE stratum_local_connected_ws_clients gauge\n"
        << "stratum_local_connected_ws_clients " << stats.active_ws_clients << "\n"
        << "# HELP stratum_local_connected_clients Backward-compatible total connected clients\n"
        << "# TYPE stratum_local_connected_clients gauge\n"
        << "stratum_local_connected_clients " << stats.active_miners << "\n"
        << "# HELP stratum_local_connected_capnp_clients Number of active binary Cap'n Proto WebSocket miners\n"
        << "# TYPE stratum_local_connected_capnp_clients gauge\n"
        << "stratum_local_connected_capnp_clients " << stats.active_capnp_clients << "\n"
        << "# HELP stratum_local_connected_json_clients Number of active JSON WebSocket observability clients\n"
        << "# TYPE stratum_local_connected_json_clients gauge\n"
        << "stratum_local_connected_json_clients " << stats.active_json_clients << "\n"
        << "# HELP stratum_local_estimated_hashrate_hashes_per_second Aggregate estimated hashrate in H/s\n"
        << "# TYPE stratum_local_estimated_hashrate_hashes_per_second gauge\n"
        << "stratum_local_estimated_hashrate_hashes_per_second " << static_cast<uint64_t>(stats.estimated_hashrate_h_s) << "\n"
        << "# HELP stratum_local_shares_accepted_total Total shares accepted\n"
        << "# TYPE stratum_local_shares_accepted_total counter\n"
        << "stratum_local_shares_accepted_total " << stats.total_shares_accepted << "\n"
        << "# HELP stratum_local_shares_rejected_total Total shares rejected\n"
        << "# TYPE stratum_local_shares_rejected_total counter\n"
        << "stratum_local_shares_rejected_total " << stats.total_shares_rejected << "\n"
        << "# HELP stratum_local_chain_tip_height Active chain tip height\n"
        << "# TYPE stratum_local_chain_tip_height gauge\n"
        << "stratum_local_chain_tip_height " << stats.tip_height << "\n";
    return oss.str();
}

} // namespace stratum_local
