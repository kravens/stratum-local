#pragma once

#include "stratum-local/endpoint.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/prefix_slicer.h"
#include "stratum-local/vardiff.h"
#include "stratum-local/logging.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>
#include <arpa/inet.h>

#include <vector>
#include <string>
#include <memory>
#include <unordered_map>
#include <mutex>
#include <atomic>

namespace stratum_local {

struct SplitterRouteConfig {
    Endpoint endpoint;
    std::string tag;      // e.g. "solo", "ocean"
    double weight{1.0};   // proportional weight (e.g. 70.0, 30.0)
};

struct SplitterConfig {
    std::vector<SplitterRouteConfig> routes;
    Endpoint listen_endpoint{Endpoint::parse("tcp://0.0.0.0:3332")};
    std::string user_agent{"stratum-splitter/0.1.0"};
    bool allow_fallback{true};
    VardiffConfig vardiff;
    uint32_t inactivity_timeout_seconds{180};
    uint64_t nominal_hashrate{0};
    std::string config_file_path;
    LogLevel log_level{LogLevel::INFO};
};

class HashrateSplitter : public kj::AsyncObject {
public:
    HashrateSplitter(kj::AsyncIoContext& context, SplitterConfig config);
    ~HashrateSplitter();

    kj::Promise<void> start();
    void stop();

    bool isUpstreamConnected(size_t idx) const;
    size_t activeWorkersOnUpstream(size_t idx) const;
    uint64_t allocatedHashrateOnUpstream(size_t idx) const;

private:
    struct UpstreamState {
        size_t index{0};
        SplitterRouteConfig config;
        kj::Own<kj::AsyncIoStream> stream;
        bool connected{false};
        uint8_t len_buf[4]{};

        uint32_t worker_prefix{0};

        std::vector<uint8_t> current_job;
        std::array<uint8_t, 32> target{};

        uint64_t allocated_hashrate{0};
        size_t worker_count{0};
    };

    struct SessionRoute {
        size_t upstream_idx{0};
        uint64_t nominal_hashrate{0};
    };

    struct PendingShareReq {
        uint8_t downstream_share_id{0};
        uint32_t session_id{0};
        kj::Own<kj::PromiseFulfiller<StratumTcpServer::ShareResult>> fulfiller;
    };

    kj::AsyncIoContext& m_context;
    SplitterConfig m_config;
    std::atomic<bool> m_running{true};

    // Upstreams
    std::vector<std::unique_ptr<UpstreamState>> m_upstreams;

    // Session Routing Map: session_id -> SessionRoute
    mutable std::mutex m_routes_mutex;
    std::unordered_map<uint32_t, SessionRoute> m_session_routes;

    // Pending shares per upstream: (upstream_idx << 8) | share_id -> PendingShareReq
    std::mutex m_pending_shares_mutex;
    uint8_t m_next_upstream_share_id{1};
    std::unordered_map<uint16_t, PendingShareReq> m_pending_shares;

    // Downstream server
    std::unique_ptr<StratumTcpServer> m_downstream_server;
    kj::Own<kj::ConnectionReceiver> m_downstream_receiver;

    // Route matching
    size_t selectUpstream(const std::string& user_identity, uint64_t nominal_hashrate);

    // Upstream methods
    kj::Promise<void> connectUpstream(size_t idx);
    kj::Promise<void> upstreamReadLoop(size_t idx);
    void handleUpstreamMessage(size_t idx, capnp::FlatArrayMessageReader& reader, kj::ArrayPtr<const uint8_t> raw_bytes);

    // Downstream listener & dispatch
    kj::Promise<void> listenDownstream();
    kj::Promise<void> acceptLoop(kj::ConnectionReceiver& receiver);

    // Downstream event hooks
    void onClientRegister(std::shared_ptr<ClientSession> session, const stratum::capnp::RegisterRequest::Reader& req);
    std::vector<uint8_t> onClientGetJob(const ClientSession& session);
    void onClientDisconnect(uint32_t session_id);

    kj::Promise<StratumTcpServer::ShareResult> handleDownstreamShare(
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<ClientSession> session);
};

} // namespace stratum_local
