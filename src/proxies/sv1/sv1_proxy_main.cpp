#include "stratum-local/sv1_downstream.h"
#include "stratum-local/sv1_upstream.h"
#include "stratum-local/logging.h"
#include "stratum-local/common.h"

#include <kj/async-io.h>
#include <iostream>
#include <string>
#include <cstdlib>
#include <csignal>

using namespace stratum_local;

namespace {

void print_help(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n\n"
              << "Stratum SV1 Bidirectional Proxy (stratum-sv1-proxy)\n"
              << "Bridges between modern Stratum Local (Cap'n Proto) and legacy Stratum V1 (JSON-RPC).\n\n"
              << "Operational Modes:\n"
              << "  --mode downstream  (Mode A: local upstream -> SV1 downstream ASIC gateway)\n"
              << "  --mode upstream    (Mode B: SV1 upstream pool -> local downstream bridge)\n"
              << "  --mode auto        (Auto-select mode based on upstream scheme; default)\n\n"
              << "Options:\n"
              << "  --upstream <url|host:port>   Upstream endpoint\n"
              << "                               Mode A default: 127.0.0.1:3332 (stratum-locald)\n"
              << "                               Mode B example: stratum+tcp://pool.example.com:3333\n"
              << "  --listen <host:port>         Downstream listen address\n"
              << "                               Mode A default: 0.0.0.0:3333\n"
              << "                               Mode B default: 0.0.0.0:3332\n"
              << "  --user <username>            Worker username for Mode B pool authentication\n"
              << "  --pass <password>            Worker password for Mode B pool (default: 'x')\n"
              << "  --extranonce2-size <bytes>   Extranonce2 size in bytes for downstream SV1 (default: 2)\n"
              << "  --diff <difficulty>          Initial difficulty for downstream miners (default: 1.0)\n"
              << "  --log-level <level>          Log level: debug, info, warn, error (default: info)\n"
              << "  --help, -h                   Show this help message\n";
}

bool parse_host_port(std::string_view input, std::string& out_host, uint16_t& out_port, uint16_t default_port) {
    // Strip scheme if present
    size_t scheme_pos = input.find("://");
    if (scheme_pos != std::string_view::npos) {
        input = input.substr(scheme_pos + 3);
    }

    size_t colon_pos = input.rfind(':');
    if (colon_pos == std::string_view::npos) {
        out_host = std::string(input);
        out_port = default_port;
        return true;
    }

    out_host = std::string(input.substr(0, colon_pos));
    std::string_view port_str = input.substr(colon_pos + 1);
    char* end = nullptr;
    unsigned long p = std::strtoul(std::string(port_str).c_str(), &end, 10);
    if (p == 0 || p > 65535) {
        return false;
    }
    out_port = static_cast<uint16_t>(p);
    return true;
}

} // anonymous namespace

int main(int argc, char* argv[]) {
    std::string mode_str = "auto";
    std::string upstream_str;
    std::string listen_str;
    std::string user = "proxy_worker";
    std::string pass = "x";
    uint8_t extranonce2_size = 2;
    double initial_diff = 1.0;
    std::string log_level = "info";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_help(argv[0]);
            return 0;
        } else if (arg == "--mode" && i + 1 < argc) {
            mode_str = argv[++i];
        } else if (arg == "--upstream" && i + 1 < argc) {
            upstream_str = argv[++i];
        } else if (arg == "--listen" && i + 1 < argc) {
            listen_str = argv[++i];
        } else if (arg == "--user" && i + 1 < argc) {
            user = argv[++i];
        } else if (arg == "--pass" && i + 1 < argc) {
            pass = argv[++i];
        } else if (arg == "--extranonce2-size" && i + 1 < argc) {
            extranonce2_size = static_cast<uint8_t>(std::atoi(argv[++i]));
        } else if (arg == "--diff" && i + 1 < argc) {
            initial_diff = std::atof(argv[++i]);
        } else if (arg == "--log-level" && i + 1 < argc) {
            log_level = argv[++i];
        } else {
            std::cerr << "Unknown argument: " << arg << "\nRun " << argv[0] << " --help for usage.\n";
            return 1;
        }
    }

    set_log_level(parse_log_level(log_level));
    init_crypto();

    // Auto-detect mode if requested
    bool is_upstream_mode = false;
    if (mode_str == "upstream") {
        is_upstream_mode = true;
    } else if (mode_str == "downstream") {
        is_upstream_mode = false;
    } else {
        // Auto
        if (upstream_str.find("stratum+tcp://") != std::string::npos ||
            upstream_str.find("sv1://") != std::string::npos) {
            is_upstream_mode = true;
        } else {
            is_upstream_mode = false;
        }
    }

    // Set default endpoints based on resolved mode
    if (upstream_str.empty()) {
        upstream_str = is_upstream_mode ? "127.0.0.1:3333" : "127.0.0.1:3332";
    }
    if (listen_str.empty()) {
        listen_str = is_upstream_mode ? "0.0.0.0:3332" : "0.0.0.0:3333";
    }

    std::string up_host;
    uint16_t up_port = 0;
    if (!parse_host_port(upstream_str, up_host, up_port, is_upstream_mode ? 3333 : 3332)) {
        std::cerr << "Invalid --upstream address: " << upstream_str << "\n";
        return 1;
    }

    std::string listen_host;
    uint16_t listen_port = 0;
    if (!parse_host_port(listen_str, listen_host, listen_port, is_upstream_mode ? 3332 : 3333)) {
        std::cerr << "Invalid --listen address: " << listen_str << "\n";
        return 1;
    }

    SL_LOG_INFO("=== Stratum SV1 Proxy (Mode: " << (is_upstream_mode ? "Upstream Pool Bridge" : "Downstream ASIC Gateway") << ") ===");
    SL_LOG_INFO("Upstream: " << up_host << ":" << up_port);
    SL_LOG_INFO("Listening: " << listen_host << ":" << listen_port);

    auto io_context = kj::setupAsyncIo();

    if (is_upstream_mode) {
        Sv1UpstreamConfig cfg;
        cfg.pool_host = up_host;
        cfg.pool_port = up_port;
        cfg.user = user;
        cfg.pass = pass;
        cfg.listen_host = listen_host;
        cfg.listen_port = listen_port;

        Sv1UpstreamBridge bridge(io_context, std::move(cfg));
        auto promise = bridge.start();
        promise.wait(io_context.waitScope);
    } else {
        Sv1DownstreamConfig cfg;
        cfg.upstream_host = up_host;
        cfg.upstream_port = up_port;
        cfg.listen_host = listen_host;
        cfg.listen_port = listen_port;
        cfg.extranonce2_size = extranonce2_size;
        cfg.initial_difficulty = initial_diff;

        Sv1DownstreamGateway gateway(io_context, std::move(cfg));
        auto promise = gateway.start();
        promise.wait(io_context.waitScope);
    }

    return 0;
}
