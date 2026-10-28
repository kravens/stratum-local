#include "stratum-local/failover_arbiter.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/daemon_runner.h"
#include <iostream>

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<FailoverArbiter, FailoverConfig>(
        argc, argv, "stratum-failover",
        load_failover_config,
        [](FailoverConfig& config) {
            set_log_level(config.log_level);

            if (config.upstreams.empty()) {
                config.upstreams.push_back(Endpoint::parse("tcp://127.0.0.1:3332"));
            }

            std::cout << "Starting stratum-failover with " << config.upstreams.size() << " upstreams...\n";
            for (size_t i = 0; i < config.upstreams.size(); ++i) {
                std::cout << "  [" << i << "] " << config.upstreams[i].to_string() << "\n";
            }
            std::cout << "  Listen: " << config.listen_endpoint.to_string() << "\n";
        });
}
