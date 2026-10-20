#include "stratum-local/hashrate_splitter.h"
#include "stratum-local/service_config.h"
#include <iostream>
#include <vector>
#include <string>
#include <csignal>

int main(int argc, char* argv[]) {
    stratum_local::SplitterConfig config;
    std::string err_msg;
    if (!stratum_local::load_splitter_config(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        std::cerr << "Configuration error: " << err_msg << "\n";
        return 1;
    }

    stratum_local::set_log_level(config.log_level);

    if (config.routes.empty()) {
        config.routes.push_back(stratum_local::SplitterRouteConfig{
            stratum_local::Endpoint::parse("tcp://127.0.0.1:3332"), "solo", 1.0
        });
        config.routes.push_back(stratum_local::SplitterRouteConfig{
            stratum_local::Endpoint::parse("tcp://127.0.0.1:3333"), "ocean", 1.0
        });
    }

    std::cout << "Starting stratum-splitter with " << config.routes.size() << " routes...\n";
    for (size_t i = 0; i < config.routes.size(); ++i) {
        std::cout << "  [" << i << "] " << config.routes[i].endpoint.to_string();
        if (!config.routes[i].tag.empty()) std::cout << " (tag: " << config.routes[i].tag << ")";
        std::cout << " (weight: " << config.routes[i].weight << ")\n";
    }
    std::cout << "  Listen: " << config.listen_endpoint.to_string() << "\n";

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    auto splitter = std::make_unique<stratum_local::HashrateSplitter>(io_context, config);

    std::signal(SIGINT, [](int) {
        std::cout << "\nCaught SIGINT, shutting down stratum-splitter...\n";
        std::exit(0);
    });
    std::signal(SIGTERM, [](int) {
        std::cout << "\nCaught SIGTERM, shutting down stratum-splitter...\n";
        std::exit(0);
    });

    splitter->start().wait(waitScope);
    return 0;
}
