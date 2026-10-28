#include "stratum-local/sv1_downstream.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/common.h"
#include "stratum-local/daemon_runner.h"

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<Sv1DownstreamGateway, Sv1MinerGatewayConfig>(
        argc, argv, "stratum-sv1-miner-gateway",
        load_sv1_miner_gateway_config,
        [](Sv1MinerGatewayConfig& config) {
            set_log_level(config.log_level);
            init_crypto();

            auto up_ep = config.effective_upstream_endpoint();
            auto listen_ep = config.effective_listen_endpoint();

            SL_LOG_INFO("=== Stratum SV1 Miner Gateway (Downstream Miner Gateway) ===");
            SL_LOG_INFO("Upstream (stratum-locald): " << up_ep.to_string());
            SL_LOG_INFO("Listening (SV1 Miners):    " << listen_ep.to_string());
        });
}
