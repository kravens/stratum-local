#include "stratum-local/sv1_upstream.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/common.h"

#include <kj/async-io.h>
#include <iostream>
#include <string>

using namespace stratum_local;

int main(int argc, char* argv[]) {
    Sv1BridgeConfig config;
    std::string err_msg;
    if (!load_sv1_bridge_config(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        std::cerr << "Configuration error: " << err_msg << "\n";
        return 1;
    }

    set_log_level(config.log_level);
    init_crypto();

    auto pool_ep = config.effective_pool_endpoint();
    auto listen_ep = config.effective_listen_endpoint();

    SL_LOG_INFO("=== Stratum SV1 Bridge (Upstream Pool Bridge) ===");
    SL_LOG_INFO("Pool (Legacy SV1 Pool):    " << pool_ep.to_string());
    SL_LOG_INFO("Listening (stratum-local): " << listen_ep.to_string());

    auto io_context = kj::setupAsyncIo();

    Sv1UpstreamBridge bridge(io_context, std::move(config));
    auto promise = bridge.start();
    promise.wait(io_context.waitScope);

    return 0;
}
