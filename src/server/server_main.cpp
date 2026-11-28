#include "stratum-local/server/stratum_server_daemon.h"
#include "stratum-local/config.h"
#include "stratum-local/common.h"
#include "stratum-local/daemon_runner.h"

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<StratumServerDaemon, ServerConfig>(
        argc, argv, "sl-server",
        load_server_config,
        [](ServerConfig& config) {
            std::string sha_impl = init_crypto();
            StratumServerDaemon::logStartupBanner(config, sha_impl);
        });
}
