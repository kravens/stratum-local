#include "stratum-local/ws_server.h"
#include "stratum-local/config.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"
#include "stratum-local/endpoint.h"
#include "stratum-local/logging.h"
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
#include <csignal>
#include <sstream>

namespace {

std::atomic<bool> g_running{true};
std::atomic<uint32_t> g_tip_height{0};
std::atomic<uint64_t> g_total_shares_accepted{0};
std::atomic<uint64_t> g_total_shares_rejected{0};

void handle_signal(int) {
    g_running.store(false);
}

kj::Promise<void> readExact(kj::AsyncInputStream& stream, uint8_t* buffer, size_t remaining) {
    return stream.read(buffer, 1, remaining).then([&stream, buffer, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Upstream disconnected unexpectedly");
        }
        if (amount >= remaining) {
            return kj::READY_NOW;
        }
        return readExact(stream, buffer + amount, remaining - amount);
    });
}

kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, capnp::MessageBuilder& msg) {
    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    uint32_t len = static_cast<uint32_t>(bytes.size());
    uint32_t len_be = htonl(len);

    auto buffer = kj::heapArray<uint8_t>(4 + len);
    std::memcpy(buffer.begin(), &len_be, 4);
    std::memcpy(buffer.begin() + 4, bytes.begin(), len);

    auto slice = buffer.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

class UpstreamBridge : public kj::AsyncObject {
public:
    UpstreamBridge(
        kj::Network& network,
        kj::Timer& timer,
        stratum_local::StratumWsServer& wsServer,
        stratum_local::Endpoint endpoint,
        uint32_t expectedMagic = 0)
        : m_network(network),
          m_timer(timer),
          m_ws_server(wsServer),
          m_endpoint(std::move(endpoint)),
          m_expected_magic(expectedMagic) {}

    kj::Promise<void> start() {
        return connectAndRun();
    }

private:
    kj::Network& m_network;
    kj::Timer& m_timer;
    stratum_local::StratumWsServer& m_ws_server;
    stratum_local::Endpoint m_endpoint;
    uint32_t m_expected_magic{0};
    kj::AsyncIoStream* m_stream{nullptr};
    kj::Own<kj::AsyncIoStream> m_stream_holder;
    uint8_t m_len_buf[4];
    std::vector<uint8_t> m_extranonce1;

    kj::Promise<void> connectAndRun() {
        if (!g_running.load()) return kj::READY_NOW;

        SL_LOG_INFO("[UPSTREAM] Connecting to stratum-locald at " << m_endpoint.to_string() << "...");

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
                SL_LOG_INFO("[UPSTREAM] Connected to stratum-locald!");

                // 1. Send RegisterRequest
                ::capnp::MallocMessageBuilder reg_msg;
                auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
                auto req = root.initRegisterRequest();
                req.setUserIdentity("stratum-observer");
                req.setNominalHashRate(0);
                req.setUserAgent("stratum-observer/0.1.0");

                return writeFrame(*m_stream, reg_msg);
            })
            .then([this]() -> kj::Promise<void> {
                // 2. Read RegisterResponse length prefix
                return readExact(*m_stream, m_len_buf, 4);
            })
            .then([this]() -> kj::Promise<void> {
                uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(m_len_buf));
                if (length == 0 || length > stratum_local::MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
                    return KJ_EXCEPTION(FAILED, "Invalid RegisterResponse frame length from upstream");
                }

                auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
                auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());

                return readExact(*m_stream, bytes_ptr, length)
                    .then([this, words = kj::mv(words)]() mutable -> kj::Promise<void> {
                        capnp::FlatArrayMessageReader reader(words);
                        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
                        if (!msg.isRegisterResponse()) {
                            return KJ_EXCEPTION(FAILED, "Expected RegisterResponse");
                        }
                        auto resp = msg.getRegisterResponse();
                        stratum_local::ValidatedRegisterResponse vrr;
                        std::string val_err;
                        if (!stratum_local::MessageValidator::validateRegisterResponse(resp, vrr, val_err)) {
                            SL_LOG_ERROR("[UPSTREAM] Invalid RegisterResponse: " << val_err);
                            return KJ_EXCEPTION(FAILED, val_err.c_str());
                        }
                        std::string server_identity = std::move(vrr.server_identity);
                        std::string server_agent = std::move(vrr.server_agent);
                        if (vrr.status != stratum::capnp::RegisterStatus::ACCEPTED) {
                            SL_LOG_WARN("[UPSTREAM] Registration rejected: " << vrr.reject_reason);
                            return KJ_EXCEPTION(FAILED, "Upstream registration rejected");
                        }
                        uint32_t magic = vrr.network_magic;
                        if (m_expected_magic != 0 && magic != m_expected_magic) {
                            SL_LOG_ERROR("[UPSTREAM] NetworkMagic mismatch! Expected 0x"
                                         << std::hex << m_expected_magic << " but upstream returned 0x" << magic << std::dec);
                            return KJ_EXCEPTION(FAILED, "Upstream networkMagic mismatch");
                        }
                        m_extranonce1 = std::move(vrr.session_extranonce);
                        m_ws_server.setNetworkMagic(magic);
                        SL_LOG_INFO("[UPSTREAM] Registered successfully! "
                                    << (!server_identity.empty() ? ("serverIdentity=" + server_identity + " ") : "")
                                    << (!server_agent.empty() ? ("serverAgent=" + server_agent + " ") : "")
                                    << "NetworkMagic=0x"
                                    << std::hex << magic << std::dec << " sessionExtranonce len=" << m_extranonce1.size());
                        return kj::READY_NOW;
                    });
            })
            .then([this]() -> kj::Promise<void> {
                return readLoop();
            })
            .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
                SL_LOG_WARN("[UPSTREAM] Connection error: " << e.getDescription().cStr() << ". Reconnecting in 2s...");
                m_stream = nullptr;
                return m_timer.afterDelay(2 * kj::SECONDS).then([this]() {
                    return connectAndRun();
                });
            });
    }

    kj::Promise<void> readLoop() {
        if (!g_running.load() || m_stream == nullptr) {
            return kj::READY_NOW;
        }

        return readExact(*m_stream, m_len_buf, 4).then([this]() -> kj::Promise<void> {
            uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(m_len_buf));
            if (length == 0 || length > stratum_local::MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
                return KJ_EXCEPTION(FAILED, "Invalid frame length from upstream");
            }

            auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
            auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());

            return readExact(*m_stream, bytes_ptr, length)
                .then([this, words = kj::mv(words), length]() mutable -> kj::Promise<void> {
                    std::vector<uint8_t> frame_bytes(reinterpret_cast<const uint8_t*>(words.begin()),
                                                    reinterpret_cast<const uint8_t*>(words.begin()) + length);

                    capnp::FlatArrayMessageReader reader(words);
                    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();

                    if (msg.isMiningJob()) {
                        auto job = msg.getMiningJob();
                        std::string err;
                        if (!stratum_local::MessageValidator::validateMiningJob(job, err)) {
                            SL_LOG_ERROR("[UPSTREAM] Invalid MiningJob: " << err);
                            return readLoop();
                        }
                        g_tip_height.store(job.getHeight());
                        SL_LOG_INFO("[UPSTREAM] Received MiningJob: height=" << job.getHeight()
                                    << " id=" << job.getJobId()
                                    << " reward=" << job.getTotalSats() << " sats");

                        m_ws_server.setCurrentJob(frame_bytes);
                        m_ws_server.queueBroadcast(std::move(frame_bytes));
                        m_ws_server.processPendingBroadcasts();
                    } else if (msg.isSetTarget()) {
                        auto st = msg.getSetTarget();
                        std::string err;
                        if (!stratum_local::MessageValidator::validateSetTarget(st, err)) {
                            SL_LOG_ERROR("[UPSTREAM] Invalid SetTarget: " << err);
                        } else {
                            SL_LOG_DEBUG("[UPSTREAM] Received SetTarget");
                        }
                    }

                    return readLoop();
                });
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

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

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
    UpstreamBridge bridge(network, timer, wsServer, config.upstream_endpoint, config.magic);
    auto bridgePromise = bridge.start().eagerlyEvaluate([](kj::Exception&& e) {
        SL_LOG_ERROR("[BRIDGE FATAL ERROR] " << e.getDescription().cStr());
    });

    // Wait until interrupted
    while (g_running.load()) {
        ioContext.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);
        wsServer.processPendingBroadcasts();
    }

    SL_LOG_INFO("[SHUTDOWN] Exiting stratum-observer cleanly.");
    return 0;
}
