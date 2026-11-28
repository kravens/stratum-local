#include "stratum-local/sld/sld_daemon.h"
#include "stratum-local/sld/topology.h"
#include "stratum-local/common.h"
#include "stratum-local/daemon_runner.h"
#include "stratum-local/logging.h"

using namespace stratum_local;

int main(int argc, char* argv[]) {
    TopologyConfig config;
    std::string err_msg;
    if (!load_sld_config(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        SL_LOG_ERROR("[CONFIG] " << err_msg);
        return 1;
    }

    set_log_level(config.log_level);
    init_crypto();
    SldDaemon::logTopologySummary(config);

    if (config.check_only) {
        SL_LOG_STARTUP("Topology configuration is valid (--check).");
        return 0;
    }

    auto io_context = kj::setupAsyncIo();
    SldDaemon daemon(io_context, std::move(config));

    if (!daemon.prepare(err_msg)) {
        SL_LOG_ERROR("[SLD] " << err_msg);
        return 1;
    }

    return run_daemon_loop(daemon, io_context, "sld");
}
