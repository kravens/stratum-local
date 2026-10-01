#pragma once

#include "stratum-ws/common.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <capnp/message.h>

#include <unordered_map>
#include <memory>
#include <atomic>
#include <functional>

namespace stratum_ws {

struct ClientSession {
    uint32_t session_id{0};
    std::string user_identity;
    float nominal_hash_rate{0.0f};
    std::string vendor;
    std::vector<uint8_t> extranonce_prefix;
    std::array<uint8_t, 32> target{};

    kj::WebSocket* ws{nullptr};
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
class StratumWsServer final : public kj::HttpService {
public:
    explicit StratumWsServer(uint16_t port = 8336);
    ~StratumWsServer();
#pragma GCC diagnostic pop

    // HTTP / WebSocket entry point
    kj::Promise<void> request(
        kj::HttpMethod method,
        kj::StringPtr url,
        const kj::HttpHeaders& headers,
        kj::AsyncInputStream& requestBody,
        Response& response) override;

    // Ingest an already upgraded or synthetic WebSocket session
    kj::Promise<void> acceptSession(kj::Own<kj::WebSocket> ws);

    // Broadcast a new mining job to all connected active clients
    kj::Promise<void> broadcastMiningJob(const std::vector<uint8_t>& serialized_capnp_job);

    // Thread-safe broadcast queuing and processing on the event loop thread
    void queueBroadcast(std::vector<uint8_t> job_bytes);
    void processPendingBroadcasts();

    // Cache latest block template for instant delivery to new registrants
    void setCurrentJob(std::vector<uint8_t> job_bytes);
    std::vector<uint8_t> getCurrentJob() const;

    // Optional share submission callback
    using ShareCallback = std::function<bool(const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<ClientSession> session)>;
    void setShareCallback(ShareCallback cb) { m_share_callback = std::move(cb); }

    // Number of active connected WebSocket miners
    size_t activeClientCount() const;

    // Metrics for Prometheus (/metrics)
    std::string generatePrometheusMetrics() const;

    // Header table for HttpServer binding
    const kj::HttpHeaderTable& getHeaderTable() const { return *m_header_table; }

private:
    uint16_t m_port;
    kj::HttpHeaderTable::Builder m_header_table_builder;
    kj::HttpHeaderId m_hdr_sec_websocket_protocol;
    kj::Own<const kj::HttpHeaderTable> m_header_table;

    std::atomic<uint64_t> m_next_client_id{1};

    // Client session registry & current job
    mutable std::mutex m_mutex;
    std::unordered_map<uint32_t, std::shared_ptr<ClientSession>> m_sessions;
    std::vector<uint8_t> m_current_job;
    std::vector<std::vector<uint8_t>> m_pending_broadcasts;
    ShareCallback m_share_callback;

    // Handle an individual established WebSocket connection
    kj::Promise<void> handleConnection(kj::Own<kj::WebSocket> ws, uint32_t session_id);

    // Dispatch an incoming binary Cap'n Proto message frame
    kj::Promise<void> dispatchMessage(
        kj::WebSocket& ws,
        std::shared_ptr<ClientSession> session,
        kj::ArrayPtr<const kj::byte> bytes);

    // Handlers for individual message types
    kj::Promise<void> handleRegister(
        kj::WebSocket& ws,
        std::shared_ptr<ClientSession> session,
        const stratum::capnp::RegisterRequest::Reader& req);

    kj::Promise<void> handleSubmitShare(
        kj::WebSocket& ws,
        std::shared_ptr<ClientSession> session,
        const stratum::capnp::SubmitShare::Reader& share);
};

} // namespace stratum_ws
