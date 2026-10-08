#include "stratum-local/ws_server.h"
#include "stratum-local/common.h"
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
        std::string upstreamHost,
        uint16_t upstreamPort)
        : m_network(network),
          m_timer(timer),
          m_ws_server(wsServer),
          m_upstream_host(std::move(upstreamHost)),
          m_upstream_port(upstreamPort) {}

    kj::Promise<void> start() {
        return connectAndRun();
    }

private:
    kj::Network& m_network;
    kj::Timer& m_timer;
    stratum_local::StratumWsServer& m_ws_server;
    std::string m_upstream_host;
    uint16_t m_upstream_port;
    kj::AsyncIoStream* m_stream{nullptr};
    kj::Own<kj::AsyncIoStream> m_stream_holder;
    uint8_t m_len_buf[4];

    kj::Promise<void> connectAndRun() {
        if (!g_running.load()) return kj::READY_NOW;

        SL_LOG_INFO("[UPSTREAM] Connecting to stratum-locald at " << m_upstream_host << ":" << m_upstream_port << "...");

        return m_network.parseAddress(m_upstream_host.c_str(), m_upstream_port)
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
                req.setUserIdentity("stratum-ws-proxy");
                req.setNominalHashRate(0);
                req.setUserAgent("stratum-ws-proxy/0.1.0");

                return writeFrame(*m_stream, reg_msg);
            })
            .then([this]() -> kj::Promise<void> {
                // 2. Read RegisterResponse length prefix
                return readExact(*m_stream, m_len_buf, 4);
            })
            .then([this]() -> kj::Promise<void> {
                uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(m_len_buf));
                if (length == 0 || length > 16 * 1024 * 1024 || length % sizeof(capnp::word) != 0) {
                    return KJ_EXCEPTION(FAILED, "Invalid RegisterResponse frame length from upstream");
                }

                auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
                auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());

                return readExact(*m_stream, bytes_ptr, length)
                    .then([this, words = kj::mv(words)]() mutable {
                        capnp::FlatArrayMessageReader reader(words);
                        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
                        if (!msg.isRegisterResponse()) {
                            return;
                        }
                        auto resp = msg.getRegisterResponse();
                        if (resp.getStatus() != stratum::capnp::RegisterStatus::ACCEPTED) {
                            SL_LOG_WARN("[UPSTREAM] Registration rejected: " << resp.getRejectReason().cStr());
                            return;
                        }
                        uint32_t magic = resp.getNetworkMagic();
                        m_ws_server.setNetworkMagic(magic);
                        SL_LOG_INFO("[UPSTREAM] Registered successfully! Session ID=" << resp.getSessionId()
                                    << " NetworkMagic=0x" << std::hex << magic << std::dec);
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
            if (length == 0 || length > 16 * 1024 * 1024 || length % sizeof(capnp::word) != 0) {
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
                        g_tip_height.store(job.getHeight());
                        SL_LOG_INFO("[UPSTREAM] Received MiningJob: height=" << job.getHeight()
                                    << " id=" << job.getJobId()
                                    << " reward=" << job.getTotalRewardSats() << " sats");

                        m_ws_server.setCurrentJob(frame_bytes);
                        m_ws_server.queueBroadcast(std::move(frame_bytes));
                        m_ws_server.processPendingBroadcasts();
                    } else if (msg.isSetTarget()) {
                        SL_LOG_DEBUG("[UPSTREAM] Received SetTarget");
                    }

                    return readLoop();
                });
        });
    }
};

void print_help(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n\n"
              << "Stratum Local WebSocket & JSON Observability Gateway (stratum-ws-proxy)\n\n"
              << "Options:\n"
              << "  -upstream <host:port>        Upstream stratum-locald address (default: 127.0.0.1:8336)\n"
              << "  -upstream-host <host>        Upstream stratum-locald host (default: 127.0.0.1)\n"
              << "  -upstream-port <port>        Upstream stratum-locald port (default: 8336)\n"
              << "  -port, -http-port <port>     Downstream HTTP & WebSocket port (default: 8338)\n"
              << "  -bind <address>              Listen IP address (default: 0.0.0.0)\n"
              << "  -allowed-origins <origins>   Comma-separated CSWSH origin whitelist (default: empty)\n"
              << "  -enable-json-mining          Permit share submissions over /ws/json (default: broadcast-only)\n"
              << "  -h, --help                   Display this help message and exit\n";
}

} // anonymous namespace

int main(int argc, char* argv[]) {
    std::string upstream_host = "127.0.0.1";
    uint16_t upstream_port = 8336;
    uint16_t http_port = 8338;
    std::string bind_address = "0.0.0.0";
    bool enable_json_mining = false;
    std::vector<std::string> allowed_origins;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_help(argv[0]);
            return 0;
        } else if ((arg == "-upstream" || arg == "--upstream") && i + 1 < argc) {
            std::string val = argv[++i];
            auto colon = val.find(':');
            if (colon != std::string::npos) {
                upstream_host = val.substr(0, colon);
                upstream_port = static_cast<uint16_t>(std::stoi(val.substr(colon + 1)));
            } else {
                upstream_host = val;
            }
        } else if (arg.rfind("-upstream=", 0) == 0 || arg.rfind("--upstream=", 0) == 0) {
            size_t eq = arg.find('=');
            std::string val = arg.substr(eq + 1);
            auto colon = val.find(':');
            if (colon != std::string::npos) {
                upstream_host = val.substr(0, colon);
                upstream_port = static_cast<uint16_t>(std::stoi(val.substr(colon + 1)));
            } else {
                upstream_host = val;
            }
        } else if ((arg == "-upstream-host" || arg == "--upstream-host") && i + 1 < argc) {
            upstream_host = argv[++i];
        } else if ((arg == "-upstream-port" || arg == "--upstream-port") && i + 1 < argc) {
            upstream_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if ((arg == "-port" || arg == "--port" || arg == "-http-port" || arg == "--http-port") && i + 1 < argc) {
            http_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg.rfind("-port=", 0) == 0 || arg.rfind("--port=", 0) == 0 ||
                   arg.rfind("-http-port=", 0) == 0 || arg.rfind("--http-port=", 0) == 0) {
            size_t eq = arg.find('=');
            http_port = static_cast<uint16_t>(std::stoi(arg.substr(eq + 1)));
        } else if ((arg == "-bind" || arg == "--bind") && i + 1 < argc) {
            bind_address = argv[++i];
        } else if (arg.rfind("-bind=", 0) == 0 || arg.rfind("--bind=", 0) == 0) {
            size_t eq = arg.find('=');
            bind_address = arg.substr(eq + 1);
        } else if (arg == "-enable-json-mining" || arg == "--enable-json-mining") {
            enable_json_mining = true;
        } else if ((arg == "-allowed-origins" || arg == "--allowed-origins") && i + 1 < argc) {
            std::string csv = argv[++i];
            std::stringstream ss(csv);
            std::string item;
            while (std::getline(ss, item, ',')) {
                if (!item.empty()) allowed_origins.push_back(item);
            }
        } else if (arg.rfind("-allowed-origins=", 0) == 0 || arg.rfind("--allowed-origins=", 0) == 0) {
            size_t eq = arg.find('=');
            std::stringstream ss(arg.substr(eq + 1));
            std::string item;
            while (std::getline(ss, item, ',')) {
                if (!item.empty()) allowed_origins.push_back(item);
            }
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::cout << "========================================================================\n"
              << " Stratum Local WebSocket & JSON Observability Gateway (stratum-ws-proxy)\n"
              << "========================================================================\n"
              << "  Upstream stratum-locald : " << upstream_host << ":" << upstream_port << "\n"
              << "  HTTP / WebSockets Port  : " << http_port << " (" << bind_address << ":" << http_port << ")\n"
              << "    * Binary WebSocket    : /ws/capnp (stratum-local.capnp.v1)\n"
              << "    * JSON WebSocket      : /ws/json (stratum-local.json.v1)\n"
              << "    * REST Polling        : /job.json\n"
              << "    * REST Status         : / or /status\n"
              << "    * REST Prometheus     : /metrics\n"
              << "  JSON Mining Policy      : " << (enable_json_mining ? "ENABLED (shares accepted)" : "DISABLED (broadcast-only)") << "\n";
    if (!allowed_origins.empty()) {
        std::cout << "  CSWSH Allowed Origins   : ";
        for (size_t i = 0; i < allowed_origins.size(); ++i) {
            std::cout << allowed_origins[i] << (i + 1 < allowed_origins.size() ? ", " : "\n");
        }
    }
    std::cout << "========================================================================\n" << std::endl;

    auto ioContext = kj::setupAsyncIo();
    auto& waitScope = ioContext.waitScope;
    auto& network = ioContext.provider->getNetwork();
    auto& timer = ioContext.provider->getTimer();

    stratum_local::StratumWsServer wsServer(http_port, enable_json_mining, allowed_origins);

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
    auto httpAddr = network.parseAddress(bind_address.c_str(), http_port).wait(waitScope);
    auto httpReceiver = httpAddr->listen();
    kj::HttpServer kjHttpServer(timer, wsServer.getHeaderTable(), wsServer);
    auto httpListenPromise = kjHttpServer.listenHttp(*httpReceiver).eagerlyEvaluate([](kj::Exception&& e) {
        SL_LOG_ERROR("[HTTP ACCEPT ERROR] " << e.getDescription().cStr());
    });

    SL_LOG_INFO("[NET] WebSocket & REST Gateway listening on " << bind_address << ":" << http_port);

    // 2. Connect to Upstream stratum-locald
    UpstreamBridge bridge(network, timer, wsServer, upstream_host, upstream_port);
    auto bridgePromise = bridge.start().eagerlyEvaluate([](kj::Exception&& e) {
        SL_LOG_ERROR("[BRIDGE FATAL ERROR] " << e.getDescription().cStr());
    });

    // Wait until interrupted
    while (g_running.load()) {
        ioContext.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);
        wsServer.processPendingBroadcasts();
    }

    SL_LOG_INFO("[SHUTDOWN] Exiting stratum-ws-proxy cleanly.");
    return 0;
}
