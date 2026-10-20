#include "stratum-local/stratum_pool.h"
#include "stratum-local/service_config.h"
#include <iostream>
#include <memory>
#include <csignal>

int main(int argc, char* argv[]) {
    stratum_local::PoolConfig config;
    std::string err_msg;
    if (!stratum_local::load_pool_config(argc, argv, config, err_msg)) {
        if (err_msg != "help") {
            std::cerr << "Configuration error: " << err_msg << "\n";
            return 1;
        }
        return 0;
    }

    stratum_local::set_log_level(config.log_level);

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
