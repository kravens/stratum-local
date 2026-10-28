#include "stratum-local/ws_server.h"
#include "stratum-local/config.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"
#include "stratum-local/endpoint.h"
#include "stratum-local/logging.h"
#include "stratum-local/framing.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <capnp/message.h>
#include <capnp/serialize.h>
#include <arpa/inet.h>

#include <iostream>
#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include "stratum-local/daemon_runner.h"
#include <sstream>

namespace {

std::atomic<uint32_t> g_tip_height{0};
std::atomic<uint64_t> g_total_shares_accepted{0};
std::atomic<uint64_t> g_total_shares_rejected{0};

class UpstreamBridge : public kj::AsyncObject {
public:
    UpstreamBridge(
        kj::Network& network,
        kj::Timer& timer,
        stratum_local::StratumWsServer& wsServer,
        stratum_local::Endpoint endpoint,
        uint32_t expectedMagic = 0,
        std::string identity = "stratum-observer")
        : m_network(network),
          m_timer(timer),
          m_ws_server(wsServer),
          m_endpoint(std::move(endpoint)),
          m_expected_magic(expectedMagic),
          m_identity(std::move(identity)) {}

    kj::Promise<void> start() {
        return connectAndRun();
    }

private:
    kj::Network& m_network;
    kj::Timer& m_timer;
    stratum_local::StratumWsServer& m_ws_server;
    stratum_local::Endpoint m_endpoint;
    uint32_t m_expected_magic{0};
    std::string m_identity;
    kj::AsyncIoStream* m_stream{nullptr};
    kj::Own<kj::AsyncIoStream> m_stream_holder;
    std::string m_server_identity;
    std::string m_server_agent;
    std::string upstream_name() const {
        return !m_server_identity.empty() ? m_server_identity : "UPSTREAM";
    }
    std::vector<uint8_t> m_session_extranonce;

    kj::Promise<void> connectAndRun() {
        if (!stratum_local::DaemonSignalWatcher::is_running()) return kj::READY_NOW;

        SL_LOG_INFO("[" << upstream_name() << "] Connecting to " << m_endpoint.to_string() << "...");

        kj::Promise<kj::Own<kj::NetworkAddress>> addrPromise = nullptr;
        if (m_endpoint.type == stratum_local::EndpointType::UNIX_SOCKET) {
            addrPromise = m_network.parseAddress(("unix:" + m_endpoint.host_or_path).c_str());
        } else {
            addrPromise = m_network.parseAddress(m_endpoint.host_or_path.c_str(), m_endpoint.port);
        }

        return addrPromise
            .then([](kj::Own<kj::NetworkAddress> addr) {
                return addr->connect();
            })
            .then([this](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
                m_stream = stream.get();
                m_stream_holder = kj::mv(stream);
                SL_LOG_INFO("[" << upstream_name() << "] Connected to " << m_endpoint.to_string() << "!");

                stratum_local::UpstreamRegistrationConfig reg_cfg;
                reg_cfg.user_identity = !m_identity.empty() ? m_identity : "stratum-observer";
                reg_cfg.nominal_hashrate = 0;
                reg_cfg.user_agent = "stratum-observer/0.1.0";
                reg_cfg.expected_magic = m_expected_magic;

                return stratum_local::performUpstreamRegistration(*m_stream, upstream_name(), reg_cfg)
                    .then([this](stratum_local::UpstreamSessionInfo info) {
                        m_server_identity = std::move(info.server_identity);
                        m_server_agent = std::move(info.server_agent);
                        m_session_extranonce = std::move(info.session_extranonce);
                        m_ws_server.setServerIdentity(m_server_identity);
                        m_ws_server.setServerAgent(m_server_agent);
                        m_ws_server.setNetworkMagic(info.network_magic);
                    });
            })
            .then([this]() -> kj::Promise<void> {
                return readLoop();
            })
            .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
                SL_LOG_WARN("[" << upstream_name() << "] Connection error: " << e.getDescription().cStr() << ". Reconnecting in 2s...");
                m_stream = nullptr;
                return m_timer.afterDelay(2 * kj::SECONDS).then([this]() {
                    return connectAndRun();
                });
            });
    }

    kj::Promise<void> readLoop() {
        if (!stratum_local::DaemonSignalWatcher::is_running() || m_stream == nullptr) {
            return kj::READY_NOW;
        }

        return stratum_local::readFrame(*m_stream).then([this](kj::Array<capnp::word> words) mutable -> kj::Promise<void> {
            auto bytes = words.asBytes();
            std::vector<uint8_t> frame_bytes(bytes.begin(), bytes.end());

            capnp::FlatArrayMessageReader reader(words);
            stratum::capnp::StratumMessage::Reader msg;
            std::string err;
            if (!stratum_local::MessageValidator::validateReader(reader, msg, err)) {
                SL_LOG_ERROR("[" << upstream_name() << "] Invalid message: " << err);
                return readLoop();
            }

                    if (msg.isMiningJob()) {
                        auto job = msg.getMiningJob();
                        g_tip_height.store(job.getHeight());
                        SL_LOG_INFO("[" << upstream_name() << "] Received MiningJob: height=" << job.getHeight()
                                    << " id=" << job.getJobId()
                                    << " reward=" << job.getTotalSats() << " sats");

                        m_ws_server.setCurrentJob(frame_bytes);
                        m_ws_server.queueBroadcast(std::move(frame_bytes));
                        m_ws_server.processPendingBroadcasts();
                    } else if (msg.isSetTarget()) {
                        SL_LOG_DEBUG("[" << upstream_name() << "] Received SetTarget");
                    }

                    return readLoop();
                });
    }
};

} // anonymous namespace

int main(int argc, char* argv[]) {
    stratum_local::ObserverConfig config;
    std::string err_msg;
    if (!stratum_local::load_observer_config(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        std::cerr << "Configuration error: " << err_msg << "\n";
        return 1;
    }

    stratum_local::set_log_level(config.log_level);

    stratum_local::DaemonSignalWatcher::install();

    std::cout << "========================================================================\n"
              << " Stratum Local Observability & Telemetry Gateway (stratum-observer)     \n"
              << "========================================================================\n"
              << "  Upstream stratum-locald : " << config.upstream_endpoint.to_string() << "\n"
              << "  HTTP / WebSockets Port  : " << config.http_port << " (" << config.bind_address << ":" << config.http_port << ")\n"
              << "    * Binary WebSocket    : /ws/capnp (stratum-local)\n"
              << "    * JSON WebSocket      : /ws/json (text JSON stream)\n"
              << "    * REST Polling        : /job.json\n"
              << "    * REST Status         : / or /status\n"
              << "    * REST Prometheus     : /metrics\n"
              << "  Share Submission Policy : " << (config.accept_shares ? "ENABLED (shares accepted)" : "DISABLED (broadcast-only)") << "\n";
    if (!config.allowed_origins.empty()) {
        std::cout << "  CSWSH Allowed Origins   : ";
        for (size_t i = 0; i < config.allowed_origins.size(); ++i) {
            std::cout << config.allowed_origins[i] << (i + 1 < config.allowed_origins.size() ? ", " : "\n");
        }
    }
    std::cout << "========================================================================\n" << std::endl;

    auto ioContext = kj::setupAsyncIo();
    auto& waitScope = ioContext.waitScope;
    auto& network = ioContext.provider->getNetwork();
    auto& timer = ioContext.provider->getTimer();

    stratum_local::StratumWsServer wsServer(config.http_port, config.accept_shares, config.allowed_origins);

    wsServer.setStatsProvider([&wsServer]() -> stratum_local::ServerTelemetryStats {
        stratum_local::ServerTelemetryStats stats;
        stats.active_ws_clients = wsServer.activeClientCount();
        stats.active_capnp_clients = wsServer.activeCapnpClientCount();
        stats.active_json_clients = wsServer.activeJsonClientCount();
        stats.active_miners = stats.active_ws_clients;
        stats.tip_height = g_tip_height.load();
        stats.total_shares_accepted = g_total_shares_accepted.load();
        stats.total_shares_rejected = g_total_shares_rejected.load();
        return stats;
    });

    // 1. Bind HTTP/WS Server
    auto httpAddr = network.parseAddress(config.bind_address.c_str(), config.http_port).wait(waitScope);
    auto httpReceiver = httpAddr->listen();
    kj::HttpServer kjHttpServer(timer, wsServer.getHeaderTable(), wsServer);
    auto httpListenPromise = kjHttpServer.listenHttp(*httpReceiver).eagerlyEvaluate([](kj::Exception&& e) {
        SL_LOG_ERROR("[HTTP ACCEPT ERROR] " << e.getDescription().cStr());
    });

    SL_LOG_INFO("[NET] WebSocket & REST Gateway listening on " << config.bind_address << ":" << config.http_port);

    // 2. Connect to Upstream stratum-locald
    UpstreamBridge bridge(network, timer, wsServer, config.upstream_endpoint, config.magic, config.identity);
    auto bridgePromise = bridge.start().eagerlyEvaluate([](kj::Exception&& e) {
        SL_LOG_ERROR("[BRIDGE FATAL ERROR] " << e.getDescription().cStr());
    });

    // Wait until interrupted
    while (stratum_local::DaemonSignalWatcher::is_running()) {
        ioContext.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);
        wsServer.processPendingBroadcasts();
    }

    SL_LOG_INFO("[SHUTDOWN] Exiting stratum-observer cleanly.");
    return 0;
}
