#include "stratum-local/sv1/sv1_upstream.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/common.h"
#include "stratum-local/daemon_runner.h"

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<Sv1UpstreamBridge, Sv1UpstreamConfig>(
        argc, argv, "sl-sv1-upstream",
        load_sv1_upstream_config,
        [](Sv1UpstreamConfig& config) {
            set_log_level(config.log_level);
            init_crypto();

            auto upstream_ep = config.effective_upstream_endpoint();
            auto listen_ep = config.listen_endpoint;

            SL_LOG_STARTUP("SV1 Upstream");
            SL_LOG_STARTUP("  upstream: " << upstream_ep.to_string());
            SL_LOG_STARTUP("  listen: " << listen_ep.to_string());
        });
}
