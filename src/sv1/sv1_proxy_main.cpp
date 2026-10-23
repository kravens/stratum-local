#include "stratum-local/sv1_downstream.h"
#include "stratum-local/sv1_upstream.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/common.h"

#include <kj/async-io.h>
#include <iostream>
#include <string>
#include <cstdlib>
#include <csignal>

using namespace stratum_local;

namespace {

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
    stratum_local::Sv1ProxyConfig config;
    std::string err_msg;
    if (!stratum_local::load_sv1_proxy_config(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        std::cerr << "Configuration error: " << err_msg << "\n";
        return 1;
    }

    set_log_level(config.log_level);
    init_crypto();

    // Auto-detect mode if requested
    bool is_upstream_mode = false;
    if (config.mode == "upstream") {
        is_upstream_mode = true;
    } else if (config.mode == "downstream") {
        is_upstream_mode = false;
    } else {
        // Auto
        if (config.upstream.find("stratum+tcp://") != std::string::npos ||
            config.upstream.find("sv1://") != std::string::npos) {
            is_upstream_mode = true;
        } else {
            is_upstream_mode = false;
        }
    }

    // Set default endpoints based on resolved mode
    if (config.upstream.empty()) {
        config.upstream = is_upstream_mode ? "127.0.0.1:3333" : "127.0.0.1:3332";
    }
    if (config.listen.empty()) {
        config.listen = is_upstream_mode ? "0.0.0.0:3332" : "0.0.0.0:3333";
    }

    std::string up_host;
    uint16_t up_port = 0;
    if (!parse_host_port(config.upstream, up_host, up_port, is_upstream_mode ? 3333 : 3332)) {
        std::cerr << "Invalid --upstream address: " << config.upstream << "\n";
        return 1;
    }

    std::string listen_host;
    uint16_t listen_port = 0;
    if (!parse_host_port(config.listen, listen_host, listen_port, is_upstream_mode ? 3332 : 3333)) {
        std::cerr << "Invalid --listen address: " << config.listen << "\n";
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
        cfg.user = config.user;
        cfg.pass = config.pass;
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
        cfg.extranonce2_size = config.extranonce2_size;
        cfg.initial_difficulty = config.vardiff.initial_difficulty;
        cfg.nominal_hashrate = config.nominal_hashrate;
        cfg.magic = config.magic;
        cfg.user_agent = config.user_agent;

        Sv1DownstreamGateway gateway(io_context, std::move(cfg));
        auto promise = gateway.start();
        promise.wait(io_context.waitScope);
    }

    return 0;
}
