#include "stratum-local/config.h"
#include "stratum-local/daemon_runner.h"
#include "stratum-local/logging.h"
#include "stratum-local/stratum_router.h"

#include <iostream>

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<StratumRouter, RouterConfig>(
        argc, argv, "stratum-router",
        load_router_config,
        [](RouterConfig& config) {
            set_log_level(config.log_level);

            if (config.upstreams.empty()) {
                config.upstreams.push_back(RouterUpstreamConfig{
                    Endpoint::parse("tcp://127.0.0.1:3332"), 1.0
                });
            }

            std::cout << "Starting stratum-router with " << config.upstreams.size()
                      << " upstreams (mode: " << router_mode_name(config.mode) << ")...\n";
            for (size_t i = 0; i < config.upstreams.size(); ++i) {
                const auto& upstream = config.upstreams[i];
                std::cout << "  [" << i << "] " << upstream.endpoint.to_string()
                          << " (weight: " << upstream.weight << ")\n";
            }
            std::cout << "  Listen: " << config.listen_endpoint.to_string() << "\n";
        });
}
