#pragma once

#include "stratum-local/sv1_protocol.h"
#include "stratum-local/coinbase_splitter.h"
#include "stratum-local/vardiff.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/common.h"
#include "stratum-local/logging.h"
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
    std::string user{"proxy_worker"};
    std::string pass{"x"};
    std::string listen_host{"0.0.0.0"};
    uint16_t listen_port{3332};
};

class Sv1UpstreamBridge : public kj::AsyncObject {
public:
    Sv1UpstreamBridge(
        kj::AsyncIoContext& context,
        Sv1UpstreamConfig config);

    kj::Promise<void> start();
    void stop() {
        m_running.store(false);
        m_pool_stream = nullptr;
    }

private:
    struct PendingSubmit {
        uint32_t session_id{0};
        uint8_t share_id{0};
        kj::Own<kj::PromiseFulfiller<StratumTcpServer::ShareResult>> fulfiller;
    };

    kj::AsyncIoContext& m_context;
    Sv1UpstreamConfig m_config;
    std::atomic<bool> m_running{true};

    // Upstream pool stream and buffer
    kj::Own<kj::AsyncIoStream> m_pool_stream;
    std::string m_read_buf;
    std::vector<uint8_t> m_extranonce1;
    uint8_t m_extranonce2_size{4};
    uint64_t m_next_req_id{1};

    // Downstream server
    std::unique_ptr<StratumTcpServer> m_tcp_server;

    // Pending submits: req_id -> PendingSubmit
    std::mutex m_submits_mutex;
    std::unordered_map<uint64_t, PendingSubmit> m_pending_submits;

    kj::Promise<void> connectPool();
    kj::Promise<void> poolReadLoop();
    void processPoolLine(std::string line);

    kj::Promise<void> sendToPool(std::string msg);

    // Share submission from downstream Stratum Local miner
    kj::Promise<StratumTcpServer::ShareResult> handleDownstreamShare(
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<ClientSession> session);
};

} // namespace stratum_local
