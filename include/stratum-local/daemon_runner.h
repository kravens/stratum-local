#pragma once

#include <kj/async-io.h>
#include <iostream>
#include <atomic>
#include <csignal>
#include <string>
#include <type_traits>
#include <utility>

namespace stratum_local {

/**
 * @brief Thread-safe signal coordinator for daemons and CLI proxies.
 */
class DaemonSignalWatcher {
public:
    static void install() {
        s_running.store(true);
        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);
    }

    static bool is_running() {
        return s_running.load();
    }

    static void request_stop() {
        s_running.store(false);
    }

    static void reset() {
        s_running.store(true);
    }

private:
    static inline std::atomic<bool> s_running{true};

    static void handle_signal(int) {
        s_running.store(false);
    }
};

/**
 * @brief Standardized synchronous event loop runner for daemons.
 *
 * Drives the KJ event loop until SIGINT/SIGTERM is caught, then cleanly calls
 * stop() on the component and flushes the waitScope.
 */
template <typename Component>
int run_daemon_loop(
    Component& component,
    kj::AsyncIoContext& io_context,
    const std::string& name = "",
    kj::Duration poll_interval = 50 * kj::MILLISECONDS) {

    DaemonSignalWatcher::install();
    auto promise = component.start().eagerlyEvaluate([&name](kj::Exception&& e) {
        std::cerr << "[" << name << " FATAL ERROR] " << e.getDescription().cStr() << "\n";
        DaemonSignalWatcher::request_stop();
    });

    auto& waitScope = io_context.waitScope;
    auto& timer = io_context.provider->getTimer();

    while (DaemonSignalWatcher::is_running()) {
        timer.afterDelay(poll_interval).wait(waitScope);
    }

    if (!name.empty()) {
        std::cout << "\nShutting down " << name << " cleanly...\n";
    }
    try {
        component.stop();
        waitScope.poll();
    } catch (...) {}

    if (!name.empty()) {
        std::cout << name << " terminated cleanly.\n";
    }
    return 0;
}

/**
 * @brief Complete standardized daemon main orchestrator:
 * - Parses and validates CLI args and configuration file.
 * - Handles `--help` gracefully.
 * - Invokes user configuration callback for logging and custom options.
 * - Initializes KJ async IO context.
 * - Instantiates component and runs RAII event loop with clean signal shutdown.
 */
template <typename Component, typename Config, typename ConfigLoader, typename ConfigureFn>
int run_daemon(
    int argc,
    char* argv[],
    const std::string& name,
    ConfigLoader&& config_loader,
    ConfigureFn&& configure_fn) {

    Config config;
    std::string err_msg;
    if (!config_loader(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        std::cerr << "Configuration error: " << err_msg << "\n";
        return 1;
    }

    if constexpr (std::is_same_v<std::invoke_result_t<ConfigureFn, Config&>, bool>) {
        if (!configure_fn(config)) {
            return 1;
        }
    } else {
        configure_fn(config);
    }

    auto io_context = kj::setupAsyncIo();
    Component component(io_context, std::move(config));

    return run_daemon_loop(component, io_context, name);
}

template <typename Component, typename Config, typename ConfigLoader>
int run_daemon(
    int argc,
    char* argv[],
    const std::string& name,
    ConfigLoader&& config_loader) {
    return run_daemon<Component, Config>(
        argc, argv, name,
        std::forward<ConfigLoader>(config_loader),
        [](Config&) {});
}

} // namespace stratum_local
