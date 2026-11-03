#include "stratum-local/config.h"
#include "stratum-local/daemon_runner.h"
#include "stratum-local/logging.h"
#include "stratum-local/router/stratum_router.h"

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<StratumRouter, RouterConfig>(
        argc, argv, "sl-router",
        load_router_config,
        [](RouterConfig& config) {
            set_log_level(config.log_level);

            SL_LOG_STARTUP("sl-router: Unified Multi-Upstream Router");
            SL_LOG_STARTUP("  log level : " << log_level_to_string(config.log_level));
            SL_LOG_STARTUP("  mode      : " << router_mode_name(config.mode));
            for (size_t i = 0; i < config.upstreams.size(); ++i) {
                const auto& upstream = config.upstreams[i];
                SL_LOG_STARTUP("  upstream[" << i << "]: " << upstream.endpoint.to_string()
                               << " weight=" << upstream.weight);
            }
            for (const auto& endpoint : config.listen_endpoints) {
                SL_LOG_STARTUP("  listen    : " << endpoint.to_string());
            }
        });
}
