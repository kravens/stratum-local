#include "stratum-local/failover_arbiter.h"
#include "stratum-local/logging.h"
#include <iostream>
#include <vector>
#include <string>
#include <csignal>

using namespace stratum_local;

namespace {

std::atomic<bool> g_running{true};

void signal_handler(int) {
    g_running.store(false);
}

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n\n"
              << "Options:\n"
              << "  -u, --upstream <uri>     Upstream endpoint (can specify multiple times in priority order)\n"
              << "                           e.g. tcp://127.0.0.1:3332 or unix:///run/bitcoin/mining.sock\n"
              << "  -l, --listen <uri>       Downstream listen endpoint (default: tcp://0.0.0.0:3332)\n"
              << "  -p, --policy <policy>    Arbitration policy: hot, cold, race-to-tip, highest-reward\n"
              << "                           (default: hot)\n"
              << "      --log-level <level>  DEBUG, INFO, WARN, ERROR (default: INFO)\n"
              << "  -h, --help               Show this help message\n";
}

} // anonymous namespace

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    FailoverConfig config;
    std::string log_level = "INFO";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "-u" || arg == "--upstream") && i + 1 < argc) {
            config.upstreams.push_back(Endpoint::parse(argv[++i]));
        } else if ((arg == "-l" || arg == "--listen") && i + 1 < argc) {
            config.listen_endpoint = Endpoint::parse(argv[++i]);
        } else if ((arg == "-p" || arg == "--policy") && i + 1 < argc) {
            std::string p = argv[++i];
            if (p == "hot") config.policy = FailoverPolicy::HOT_STANDBY;
            else if (p == "cold") config.policy = FailoverPolicy::COLD_STANDBY;
            else if (p == "race-to-tip") config.policy = FailoverPolicy::RACE_TO_TIP;
            else if (p == "highest-reward") config.policy = FailoverPolicy::HIGHEST_REWARD;
            else {
                std::cerr << "Unknown policy: " << p << "\n";
                return 1;
            }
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

    set_log_level(parse_log_level(log_level));

    if (config.upstreams.empty()) {
        config.upstreams.push_back(Endpoint::parse("tcp://127.0.0.1:3332"));
    }

    std::cout << "Starting stratum-failover with " << config.upstreams.size() << " upstreams...\n";
    for (size_t i = 0; i < config.upstreams.size(); ++i) {
        std::cout << "  [" << i << "] " << config.upstreams[i].to_string() << "\n";
    }
    std::cout << "  Listen: " << config.listen_endpoint.to_string() << "\n";

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    FailoverArbiter arbiter(io_context, std::move(config));
    auto promise = arbiter.start();

    while (g_running.load()) {
        waitScope.poll();
    }

    arbiter.stop();
    std::cout << "stratum-failover terminated cleanly.\n";
    return 0;
}
