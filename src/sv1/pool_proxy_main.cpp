#include "stratum-local/sv1_upstream.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/common.h"
#include "stratum-local/daemon_runner.h"

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<Sv1UpstreamBridge, Sv1PoolProxyConfig>(
        argc, argv, "stratum-sv1-pool-proxy",
        load_sv1_pool_proxy_config,
        [](Sv1PoolProxyConfig& config) {
            set_log_level(config.log_level);
            init_crypto();

            auto pool_ep = config.effective_pool_endpoint();
            auto listen_ep = config.effective_listen_endpoint();

            SL_LOG_INFO("=== Stratum SV1 Pool Proxy (Upstream Pool Proxy) ===");
            SL_LOG_INFO("Pool (Legacy SV1 Pool):    " << pool_ep.to_string());
            SL_LOG_INFO("Listening (stratum-local): " << listen_ep.to_string());
        });
}
