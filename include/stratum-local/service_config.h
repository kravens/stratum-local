#pragma once

#include "stratum-local/logging.h"
#include "stratum-local/endpoint.h"
#include "stratum-local/vardiff.h"
#include "stratum-local/failover_arbiter.h"
#include "stratum-local/hashrate_splitter.h"
#include "stratum-local/stratum_pool.h"

#include <string>
#include <vector>
#include <cstdint>

namespace stratum_local {

struct ObserverConfig {
    std::string upstream_host = "127.0.0.1";
    uint16_t upstream_port = 3332;
    std::string bind_address = "0.0.0.0";
    uint16_t http_port = 8080;
    bool enable_json_mining = false;
    std::vector<std::string> allowed_origins;
    std::string config_file_path;
    LogLevel log_level = LogLevel::INFO;
};

/**
 * Loads configuration for stratum-observer from INI config file and CLI arguments.
 * Searches: explicit -c/-conf/--conf/--config, then ./stratum-observer.conf,
 * ~/.stratum-local/stratum-observer.conf, /etc/stratum-local/stratum-observer.conf,
 * and finally [observer] section in stratum-local.conf.
 * Returns true if successful, false if fatal error or help displayed.
 */
bool load_observer_config(int argc, char* argv[], ObserverConfig& config, std::string& err_msg);

struct Sv1ProxyConfig {
    std::string mode = "auto"; // "auto", "downstream", "upstream"
    std::string upstream;      // empty => resolved based on mode
    std::string listen;        // empty => resolved based on mode
    std::string user = "proxy_worker";
    std::string pass = "x";
    uint8_t extranonce2_size = 2;
    double initial_diff = 1.0;
    VardiffConfig vardiff;
    uint32_t inactivity_timeout_seconds = 180;
    uint64_t nominal_hashrate = 0;
    std::string user_agent = "stratum-sv1-proxy/0.1.0";
    std::string config_file_path;
    LogLevel log_level = LogLevel::INFO;
};

/**
 * Loads configuration for stratum-sv1-proxy from INI config file and CLI arguments.
 * Searches: explicit -c/-conf/--conf/--config, then ./stratum-sv1-proxy.conf,
 * ~/.stratum-local/stratum-sv1-proxy.conf, /etc/stratum-local/stratum-sv1-proxy.conf,
 * and finally [sv1-proxy]/[sv1] sections in stratum-local.conf.
 * Returns true if successful, false if fatal error or help displayed.
 */
bool load_sv1_proxy_config(int argc, char* argv[], Sv1ProxyConfig& config, std::string& err_msg);

/**
 * Loads configuration for stratum-failover from INI config file and CLI arguments.
 * Searches: explicit -c/-conf/--conf/--config, then ./stratum-failover.conf,
 * ~/.stratum-local/stratum-failover.conf, /etc/stratum-local/stratum-failover.conf,
 * and finally [failover-proxy]/[failover] sections in stratum-local.conf.
 * Returns true if successful, false if fatal error or help displayed.
 */
bool load_failover_config(int argc, char* argv[], FailoverConfig& config, std::string& err_msg);

/**
 * Loads configuration for stratum-splitter from INI config file and CLI arguments.
 * Searches: explicit -c/-conf/--conf/--config, then ./stratum-splitter.conf,
 * ~/.stratum-local/stratum-splitter.conf, /etc/stratum-local/stratum-splitter.conf,
 * and finally [splitter-proxy]/[splitter] sections in stratum-local.conf.
 * Returns true if successful, false if fatal error or help displayed.
 */
bool load_splitter_config(int argc, char* argv[], SplitterConfig& config, std::string& err_msg);

/**
 * Loads configuration for stratum-pool from INI config file and CLI arguments.
 * Searches: explicit -c/-conf/--conf/--config, then ./stratum-pool.conf,
 * ~/.stratum-local/stratum-pool.conf, /etc/stratum-local/stratum-pool.conf,
 * and finally [pool]/[stratum-pool] sections in stratum-local.conf.
 * Returns true if successful, false if fatal error or help displayed.
 */
bool load_pool_config(int argc, char* argv[], PoolConfig& config, std::string& err_msg);

} // namespace stratum_local
