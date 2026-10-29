#pragma once

#include "stratum-local/sv1/sv1_protocol.h"
#include "stratum-local/sv1/coinbase_splitter.h"
#include "stratum-local/vardiff.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/common.h"
#include "stratum-local/endpoint.h"
#include "stratum-local/framing.h"
#include "stratum-local/upstream_connection.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>

#include <memory>
#include <unordered_map>
#include <string>
#include <atomic>
#include <mutex>

namespace stratum_local {

struct Sv1UpstreamConfig {
    std::string pool_host{"127.0.0.1"};
    uint16_t pool_port{3333};
    Endpoint pool_endpoint{Endpoint::parse("tcp://127.0.0.1:3333")};
    std::string pool{"127.0.0.1:3333"};
    std::string user{"proxy_worker"};
    std::string pass{"x"};
    std::string listen_host{"0.0.0.0"};
    uint16_t listen_port{3332};
    Endpoint listen_endpoint{Endpoint::parse("tcp://0.0.0.0:3332")};
    std::string listen{"0.0.0.0:3332"};
    std::string config_file_path;
    LogLevel log_level{LogLevel::INFO};
    uint32_t version_rolling_mask{0x1fffffe0}; // Requested nVersion rolling mask; pool may narrow it
    std::string identity{"stratum-sv1-pool-proxy"};
    std::string server_agent{"stratum-sv1-pool-proxy/0.1.0"};

    Endpoint effective_pool_endpoint() const {
        if (pool_endpoint.type == EndpointType::UNIX_SOCKET) return pool_endpoint;
        if (pool_port == 0 || pool_host.rfind("unix:", 0) == 0 || (!pool_host.empty() && (pool_host.front() == '/' || pool_host.front() == '@'))) {
            return Endpoint::parse(pool_host, pool_port);
        }
        if (pool_port != 3333 || pool_host != "127.0.0.1") {
            return Endpoint::parse(pool_host + ":" + std::to_string(pool_port), pool_port);
        }
        if (!pool.empty() && pool != "127.0.0.1:3333") {
            return Endpoint::parse(pool, 3333, "127.0.0.1");
        }
        return pool_endpoint;
    }

    Endpoint effective_listen_endpoint() const {
        if (listen_endpoint.type == EndpointType::UNIX_SOCKET) return listen_endpoint;
        if (listen_port == 0 || listen_host.rfind("unix:", 0) == 0 || (!listen_host.empty() && (listen_host.front() == '/' || listen_host.front() == '@'))) {
            return Endpoint::parse(listen_host, listen_port);
        }
        if (listen_port != 3332 || listen_host != "0.0.0.0") {
            return Endpoint::parse(listen_host + ":" + std::to_string(listen_port), listen_port);
        }
        if (!listen.empty() && listen != "0.0.0.0:3332") {
            return Endpoint::parse(listen, 3332, "0.0.0.0");
        }
        return listen_endpoint;
    }
};

using Sv1PoolProxyConfig = Sv1UpstreamConfig;

class Sv1UpstreamBridge : public kj::AsyncObject {
public:
    Sv1UpstreamBridge(
        kj::AsyncIoContext& context,
        Sv1UpstreamConfig config);
    ~Sv1UpstreamBridge();

    kj::Promise<void> start();
    void stop();

private:
    struct PendingSubmit {
        uint32_t session_id{0};
        uint8_t share_id{0};
        kj::Own<kj::PromiseFulfiller<StratumTcpServer::ShareResult>> fulfiller;
    };

    kj::AsyncIoContext& m_context;
    Sv1UpstreamConfig m_config;
    std::atomic<bool> m_running{true};

    // Upstream pool connection and buffer
    std::unique_ptr<UpstreamConnection> m_pool_conn;
    std::string m_read_buf;
    std::vector<uint8_t> m_extranonce1;
    uint8_t m_extranonce2_size{4};
    uint64_t m_next_req_id{1};
    uint32_t m_version_rolling_mask{0x1fffffe0};
    bool m_version_rolling_negotiated{false};

    // Downstream server
    std::unique_ptr<StratumTcpServer> m_tcp_server;

    // Pending submits: req_id -> PendingSubmit
    std::mutex m_submits_mutex;
    std::unordered_map<uint64_t, PendingSubmit> m_pending_submits;

    kj::Promise<void> onPoolConnect();
    kj::Promise<void> poolReadLoop(kj::AsyncIoStream& stream);
    void processPoolLine(std::string line);
    void onPoolDisconnect(bool was_connected);

    // Share submission from downstream Stratum Local miner
    kj::Promise<StratumTcpServer::ShareResult> handleDownstreamShare(
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<ClientSession> session);

    // TaskSet declared last so it cancels active tasks first on destruction
    LoggingTaskErrorHandler m_task_error_handler;
    kj::TaskSet m_tasks;
};

} // namespace stratum_local
