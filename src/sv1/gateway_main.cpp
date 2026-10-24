#include "stratum-local/sv1_downstream.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/common.h"

#include <kj/async-io.h>
#include <iostream>
#include <string>

using namespace stratum_local;

int main(int argc, char* argv[]) {
    Sv1GatewayConfig config;
    std::string err_msg;
    if (!load_sv1_gateway_config(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        std::cerr << "Configuration error: " << err_msg << "\n";
        return 1;
    }

    set_log_level(config.log_level);
    init_crypto();

    auto up_ep = config.effective_upstream_endpoint();
    auto listen_ep = config.effective_listen_endpoint();

    SL_LOG_INFO("=== Stratum SV1 Gateway (Downstream ASIC Gateway) ===");
    SL_LOG_INFO("Upstream (stratum-locald): " << up_ep.to_string());
    SL_LOG_INFO("Listening (SV1 ASICs):     " << listen_ep.to_string());

    auto io_context = kj::setupAsyncIo();

    Sv1DownstreamGateway gateway(io_context, std::move(config));
    auto promise = gateway.start();
    promise.wait(io_context.waitScope);

    return 0;
}
