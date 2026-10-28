#include "stratum-local/hashrate_splitter.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/daemon_runner.h"
#include <iostream>

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<HashrateSplitter, SplitterConfig>(
        argc, argv, "stratum-splitter",
        load_splitter_config,
        [](SplitterConfig& config) {
            set_log_level(config.log_level);

            if (config.routes.empty()) {
                config.routes.push_back(SplitterRouteConfig{
                    Endpoint::parse("tcp://127.0.0.1:3332"), "solo", 1.0
                });
                config.routes.push_back(SplitterRouteConfig{
                    Endpoint::parse("tcp://127.0.0.1:3333"), "ocean", 1.0
                });
            }

            std::cout << "Starting stratum-splitter with " << config.routes.size() << " routes...\n";
            for (size_t i = 0; i < config.routes.size(); ++i) {
                std::cout << "  [" << i << "] " << config.routes[i].endpoint.to_string();
                if (!config.routes[i].tag.empty()) std::cout << " (tag: " << config.routes[i].tag << ")";
                std::cout << " (weight: " << config.routes[i].weight << ")\n";
            }
            std::cout << "  Listen: " << config.listen_endpoint.to_string() << "\n";
        });
}
