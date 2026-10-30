#include "stratum-local/sv1/sv1_downstream.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/common.h"
#include "stratum-local/daemon_runner.h"

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<Sv1DownstreamGateway, Sv1DownstreamConfig>(
        argc, argv, "sl-sv1-listener",
        load_sv1_listener_config,
        [](Sv1DownstreamConfig& config) {
            set_log_level(config.log_level);
            init_crypto();

            auto up_ep = config.effective_upstream_endpoint();
            auto listen_ep = config.listen_endpoint;

            SL_LOG_STARTUP("SV1 Listener");
            SL_LOG_STARTUP("  upstream: " << up_ep.to_string());
            SL_LOG_STARTUP("  listen  : " << listen_ep.to_string());
        });
}
