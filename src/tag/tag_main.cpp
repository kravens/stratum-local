#include "stratum-local/tag/stratum_tag.h"
#include "stratum-local/config.h"
#include "stratum-local/logging.h"
#include "stratum-local/daemon_runner.h"

using namespace stratum_local;

int main(int argc, char* argv[]) {
    return run_daemon<StratumTag, TagConfig>(
        argc, argv, "sl-tag",
        load_tag_config,
        [](TagConfig& config) -> bool {
            set_log_level(config.log_level);

            SL_LOG_STARTUP("sl-tag: Coinbase OP_RETURN Injector");
            SL_LOG_STARTUP("  log level : " << log_level_to_string(config.log_level));
            SL_LOG_STARTUP("  upstream  : " << config.upstream_endpoint.to_string());
            SL_LOG_STARTUP("  listen    : " << config.listen_endpoint.to_string());
            SL_LOG_STARTUP("  static    : " << config.payloads.size() << " OP_RETURN output(s)");
            if (!config.payload_file.empty()) {
                SL_LOG_STARTUP("  file      : " << config.payload_file
                               << " (poll " << config.poll_interval_ms << " ms)");
            }
            if (!config.graffiti.empty()) {
                SL_LOG_STARTUP("  graffiti  : \"" << config.graffiti << "\"");
            }
            return true;
        });
}
