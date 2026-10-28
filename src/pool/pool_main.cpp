#include "stratum-local/stratum_pool.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/daemon_runner.h"
#include <iostream>

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<StratumPool, PoolConfig>(
        argc, argv, "stratum-pool",
        load_pool_config,
        [](PoolConfig& config) {
            set_log_level(config.log_level);

            std::cout << "Starting stratum-pool (PPLNS Micro-Pool)...\n"
                      << "  Upstream: " << config.upstream_endpoint.to_string() << "\n"
                      << "  Listen:   " << config.listen_endpoint.to_string() << "\n"
                      << "  Fee:      " << config.pplns.pool_fee_percent << "%\n";
            if (!config.pplns.pool_fee_address.empty()) {
                std::cout << "  Fee Addr: " << config.pplns.pool_fee_address << "\n";
            }
        });
}
