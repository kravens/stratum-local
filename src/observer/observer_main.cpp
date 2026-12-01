#include "stratum-local/observer/stratum_observer.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/daemon_runner.h"

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<StratumObserver, ObserverConfig>(
        argc, argv, "sl-observer",
        load_observer_config,
        [](ObserverConfig& config) {
            set_log_level(config.log_level);

            SL_LOG_STARTUP("sl-observer: Observability & Telemetry Gateway");
            SL_LOG_STARTUP("  upstream      : " << config.upstream_endpoint.to_string());
            SL_LOG_STARTUP("  http / ws     : " << config.listen_endpoint.to_string());
            SL_LOG_STARTUP("  binary ws     : /ws/capnp (stratum-local)");
            SL_LOG_STARTUP("  json ws       : /ws/json (text JSON stream)");
            SL_LOG_STARTUP("  web dashboard : /");
            SL_LOG_STARTUP("  rest polling  : /job.json");
            SL_LOG_STARTUP("  rest status   : /status");
            SL_LOG_STARTUP("  rest metrics  : /metrics");
            SL_LOG_STARTUP("  shares        : " << (config.accept_shares ? "ENABLED (shares accepted)" : "DISABLED (broadcast-only)"));
            if (!config.allowed_origins.empty()) {
                std::string origins;
                for (size_t i = 0; i < config.allowed_origins.size(); ++i) {
                    if (i > 0) origins += ", ";
                    origins += config.allowed_origins[i];
                }
                SL_LOG_STARTUP("  allowed origins: " << origins);
            }
        });
}
