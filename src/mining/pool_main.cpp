#include "stratum-local/stratum_pool.h"
#include <iostream>
#include <vector>
#include <string>
#include <csignal>

namespace {

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n\n"
              << "Options:\n"
              << "  -u, --upstream <uri>         Upstream Bitcoin node endpoint (default: tcp://127.0.0.1:3332)\n"
              << "                               e.g. unix:///run/bitcoin/node.sock or tcp://127.0.0.1:8332\n"
              << "  -l, --listen <uri>           Downstream miner listen endpoint (default: tcp://0.0.0.0:3333)\n"
              << "      --fee <percent>          Pool fee percentage (e.g. 1.0 for 1%, default: 0.0)\n"
              << "      --fee-address <addr>     Bitcoin address for pool fee rewards\n"
              << "      --fallback-address <addr>Bitcoin address for 100% coinbase if window empty\n"
              << "      --window-diff <diff>     PPLNS window cumulative difficulty capacity (default: 10000.0)\n"
              << "      --min-diff <diff>        Minimum vardiff share difficulty (default: 0.00001)\n"
              << "      --initial-diff <diff>    Initial vardiff difficulty for undeclared workers (default: 1.0)\n"
              << "      --log-level <level>      DEBUG, INFO, WARN, ERROR (default: INFO)\n"
              << "  -h, --help                   Show this help message\n";
}

} // anonymous namespace

int main(int argc, char* argv[]) {
    stratum_local::PoolConfig config;
    std::string log_level = "INFO";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "-u" || arg == "--upstream") && i + 1 < argc) {
            config.upstream_endpoint = stratum_local::Endpoint::parse(argv[++i]);
        } else if ((arg == "-l" || arg == "--listen") && i + 1 < argc) {
            config.listen_endpoint = stratum_local::Endpoint::parse(argv[++i]);
        } else if (arg == "--fee" && i + 1 < argc) {
            config.pplns.pool_fee_percent = std::stod(argv[++i]);
        } else if (arg == "--fee-address" && i + 1 < argc) {
            config.pplns.pool_fee_address = argv[++i];
        } else if (arg == "--fallback-address" && i + 1 < argc) {
            config.pplns.fallback_address = argv[++i];
        } else if (arg == "--window-diff" && i + 1 < argc) {
            config.pplns.window_total_difficulty = std::stod(argv[++i]);
        } else if (arg == "--min-diff" && i + 1 < argc) {
            config.vardiff.min_difficulty = std::stod(argv[++i]);
        } else if (arg == "--initial-diff" && i + 1 < argc) {
            config.vardiff.initial_difficulty = std::stod(argv[++i]);
        } else if (arg == "--log-level" && i + 1 < argc) {
            log_level = argv[++i];
        } else if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    stratum_local::set_log_level(stratum_local::parse_log_level(log_level));

    std::cout << "Starting stratum-pool (PPLNS Micro-Pool)...\n"
              << "  Upstream: " << config.upstream_endpoint.to_string() << "\n"
              << "  Listen:   " << config.listen_endpoint.to_string() << "\n"
              << "  Fee:      " << config.pplns.pool_fee_percent << "%\n";
    if (!config.pplns.pool_fee_address.empty()) {
        std::cout << "  Fee Addr: " << config.pplns.pool_fee_address << "\n";
    }

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    auto pool = std::make_unique<stratum_local::StratumPool>(io_context, config);

    std::signal(SIGINT, [](int) {
        std::cout << "\nCaught SIGINT, shutting down stratum-pool...\n";
        std::exit(0);
    });
    std::signal(SIGTERM, [](int) {
        std::cout << "\nCaught SIGTERM, shutting down stratum-pool...\n";
        std::exit(0);
    });

    pool->start().wait(waitScope);
    return 0;
}
