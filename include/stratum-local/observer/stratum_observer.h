#pragma once

#include "stratum-local/config.h"
#include "stratum-local/ws_server.h"
#include "stratum-local/framing.h"
#include "stratum-local/upstream_connection.h"

#include <kj/async-io.h>
#include <kj/compat/http.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace stratum_local {

class StratumObserver : public kj::AsyncObject {
public:
    StratumObserver(kj::AsyncIoContext& context, ObserverConfig config);
    ~StratumObserver();

    kj::Promise<void> start();
    void stop();

    StratumWsServer& wsServer() { return m_ws_server; }
    const StratumWsServer& wsServer() const { return m_ws_server; }

private:
    kj::AsyncIoContext& m_context;
    ObserverConfig m_config;
    StratumWsServer m_ws_server;
    std::atomic<bool> m_running{true};
    std::atomic<uint32_t> m_tip_height{0};
    std::atomic<uint64_t> m_total_shares_accepted{0};
    std::atomic<uint64_t> m_total_shares_rejected{0};

    std::string m_server_identity;
    std::string m_server_agent;
    std::vector<uint8_t> m_session_extranonce;
    std::unique_ptr<UpstreamConnection> m_upstream;

    kj::Own<kj::ConnectionReceiver> m_http_receiver;
    std::unique_ptr<kj::HttpServer> m_http_server;

    kj::Promise<void> onUpstreamConnect(kj::AsyncIoStream& stream);
    kj::Promise<void> upstreamReadLoop(kj::AsyncIoStream& stream);

    LoggingTaskErrorHandler m_task_error_handler;
    kj::TaskSet m_tasks;
};

} // namespace stratum_local
