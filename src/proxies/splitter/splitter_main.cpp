#include "stratum-local/hashrate_splitter.h"
#include <iostream>
#include <vector>
#include <string>
#include <csignal>

namespace {

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n\n"
              << "Options:\n"
              << "  -r, --route <spec>       Define route upstream:\n"
              << "                           e.g. 'tag:solo=tcp://127.0.0.1:3332'\n"
              << "                           e.g. 'tag:ocean=unix:///run/bitcoin/ocean.sock'\n"
              << "                           e.g. 'weight:70=tcp://pool-a.org:3332'\n"
              << "                           e.g. 'weight:30=tcp://pool-b.org:3332'\n"
              << "  -l, --listen <uri>       Downstream listen endpoint (default: tcp://0.0.0.0:3332)\n"
              << "      --log-level <level>  DEBUG, INFO, WARN, ERROR (default: INFO)\n"
              << "  -h, --help               Show this help message\n";
}

} // anonymous namespace

int main(int argc, char* argv[]) {
    stratum_local::SplitterConfig config;
    std::string log_level = "INFO";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "-r" || arg == "--route") && i + 1 < argc) {
            std::string spec = argv[++i];
            // Format: tag:<name>=<uri> or weight:<val>=<uri> or just <uri>
            stratum_local::SplitterRouteConfig route;
            auto eq_pos = spec.find('=');
            if (eq_pos != std::string::npos) {
                std::string prefix = spec.substr(0, eq_pos);
                std::string uri = spec.substr(eq_pos + 1);
                route.endpoint = stratum_local::Endpoint::parse(uri);
                if (prefix.rfind("tag:", 0) == 0) {
                    route.tag = prefix.substr(4);
                } else if (prefix.rfind("weight:", 0) == 0) {
                    route.weight = std::stod(prefix.substr(7));
                } else {
                    route.tag = prefix;
                }
            } else {
                route.endpoint = stratum_local::Endpoint::parse(spec);
            }
            config.routes.push_back(std::move(route));
        } else if ((arg == "-l" || arg == "--listen") && i + 1 < argc) {
            config.listen_endpoint = stratum_local::Endpoint::parse(argv[++i]);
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
