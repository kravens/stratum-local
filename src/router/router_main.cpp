#include "stratum-local/config.h"
#include "stratum-local/daemon_runner.h"
#include "stratum-local/logging.h"
#include "stratum-local/router/stratum_router.h"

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

            SL_LOG_STARTUP("stratum-router: Unified Multi-Upstream Router");
            SL_LOG_STARTUP("  mode      : " << router_mode_name(config.mode));
            for (size_t i = 0; i < config.upstreams.size(); ++i) {
                const auto& upstream = config.upstreams[i];
                SL_LOG_STARTUP("  upstream[" << i << "]: " << upstream.endpoint.to_string()
                               << " weight=" << upstream.weight);
            }
            SL_LOG_STARTUP("  listen    : " << config.listen_endpoint.to_string());
        });
}
