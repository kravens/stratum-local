#include "stratum-local/failover_arbiter.h"
#include "stratum-local/service_config.h"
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

} // anonymous namespace

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    FailoverConfig config;
    std::string err_msg;
    if (!load_failover_config(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        std::cerr << "Configuration error: " << err_msg << "\n";
        return 1;
    }

    set_log_level(config.log_level);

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
    auto& timer = io_context.provider->getTimer();

    FailoverArbiter arbiter(io_context, std::move(config));
    auto promise = arbiter.start();

    while (g_running.load()) {
        timer.afterDelay(50 * kj::MILLISECONDS).wait(waitScope);
    }

    arbiter.stop();
    waitScope.poll();
    std::cout << "stratum-failover terminated cleanly.\n";
    return 0;
}
