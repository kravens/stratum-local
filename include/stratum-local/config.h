#pragma once

#include "stratum-local/logging.h"
#include "stratum-local/endpoint.h"
#include "stratum-local/vardiff.h"
#include "stratum-local/pplns_ledger.h"
#include "stratum-local/sv1_downstream.h"
#include "stratum-local/sv1_upstream.h"

#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include <memory>
#include <cmath>

namespace stratum_local {

// ==============================================================================
// 1. Core Daemon (stratum-locald) Configuration & Payout Models
// ==============================================================================

enum class PayoutType {
    FIXED_SATS,   // Fixed amount in satoshis
    BASIS_POINTS, // 100 bps = 1.00% = 10,000 ppm
    PPM,          // Parts per million (1,000,000 ppm = 100%)
};

struct PayoutRule {
    std::string address;
    PayoutType type = PayoutType::BASIS_POINTS;
    uint64_t value = 0; // satoshis, bps (0-10000), or ppm (0-1000000)
    std::vector<uint8_t> script_pubkey;
};

struct ServerPayoutPlan {
    std::vector<std::vector<uint8_t>> server_txouts; // Serialized standard TxOuts
    uint64_t total_server_sats = 0;
    uint64_t miner_remaining_sats = 0;
};

struct ServerConfig {
    uint32_t magic = 0xD9B4BEF9; // 4-byte network magic (defaults to Bitcoin Mainnet: 0xD9B4BEF9)
    std::string bind_address = "0.0.0.0";
    std::string socket_path = "/run/bitcoind/mining.sock";
    uint16_t tcp_port = 3332;
    std::string listen_socket = "/run/stratum-local/stratum.sock";
    size_t val_cache_size = 1000;
    bool allow_unallocated = false;
    bool allow_non_standard_payouts = false;
    std::string graffiti;
    std::string identity{"stratum-locald"};
    std::string server_agent{"stratum-locald/0.1.0"};
    std::vector<PayoutRule> payouts;
    std::string config_file_path;
    LogLevel log_level = LogLevel::INFO;
    double template_interval_s = 25.0; // Cadence in seconds to refresh block templates and reset miner watchdogs (default: 25.0s)
    uint32_t template_expiry_seconds() const {
        return static_cast<uint32_t>(std::ceil(template_interval_s * 3.0));
    }
    int64_t fee_threshold = 50000; // Minimum mempool fee increase in sats to trigger new block template
    uint32_t workers = 1; // Number of SO_REUSEPORT worker reactor threads
    uint32_t block_reserved_weight = 8000; // Coinbase weight reservation in Weight Units
    uint32_t version_rolling_mask = 0x1fffffe0; // Allowed nVersion rolling bits (BIP 323 reserved range)

    // Mining Difficulty & Hashrate Policy
    double target_share_interval_s = 10.0;
    double retarget_interval_s = 30.0;
    double vardiff_trigger_interval_s = 60.0;
    double min_difficulty = 1.0;
    std::optional<double> initial_difficulty;
    uint64_t max_hashrate = 0; // 0 = unlimited
    double max_difficulty = 1e15;
    uint32_t inactivity_timeout_seconds = 180;

    // Multicast job distribution (BIP Section A.2)
    bool enable_multicast = false;
    std::string mcast_group = "239.255.33.32";
    uint16_t mcast_port = 3332;
    uint8_t mcast_ttl = 1;

    // Companion HTTP REST & JSON Observability Stream (BIP Appendix C)
    uint16_t http_port = 8080; // 0 to disable
    bool accept_shares = false;
    std::vector<std::string> allowed_origins;
};

// ==============================================================================
// 2. Companion Service Configurations
// ==============================================================================

enum class FailoverPolicy {
    HOT_STANDBY,     // Active priority index; switches on disconnect
    COLD_STANDBY,    // Connects to backup only if primary fails
    RACE_TO_TIP,     // First upstream to deliver a new prevHash wins
    HIGHEST_REWARD,  // Highest fee reward on matching tip wins
};

struct FailoverConfig {
    std::vector<Endpoint> upstreams;
    Endpoint listen_endpoint{Endpoint::parse("tcp://0.0.0.0:3332")};
    FailoverPolicy policy{FailoverPolicy::HOT_STANDBY};
    std::string identity{"stratum-failover"};
    std::string server_agent{"stratum-failover/0.1.0"};
    std::string user_agent{"stratum-failover/0.1.0"};
    VardiffConfig vardiff;
    uint32_t inactivity_timeout_seconds{180};
    uint64_t nominal_hashrate{0};
    uint32_t magic = 0xD9B4BEF9; // defaults to Bitcoin Mainnet
    bool allow_non_standard_payouts{false};
    std::string config_file_path;
    LogLevel log_level{LogLevel::INFO};
};

struct SplitterRouteConfig {
    Endpoint endpoint;
    std::string tag;      // e.g. "solo", "ocean"
    double weight{1.0};   // proportional weight
};

struct SplitterConfig {
    std::vector<SplitterRouteConfig> routes;
    Endpoint listen_endpoint{Endpoint::parse("tcp://0.0.0.0:3332")};
    std::string identity{"stratum-splitter"};
    std::string server_agent{"stratum-splitter/0.1.0"};
    std::string user_agent{"stratum-splitter/0.1.0"};
    bool allow_fallback{true};
    VardiffConfig vardiff;
    uint32_t inactivity_timeout_seconds{180};
    uint64_t nominal_hashrate{0};
    uint32_t magic = 0xD9B4BEF9; // defaults to Bitcoin Mainnet
    bool allow_non_standard_payouts{false};
    std::string config_file_path;
    LogLevel log_level{LogLevel::INFO};
};

struct PoolConfig {
    Endpoint upstream_endpoint{Endpoint::parse("tcp://127.0.0.1:3332")};
    Endpoint listen_endpoint{Endpoint::parse("tcp://0.0.0.0:3333")};
    PplnsConfig pplns;
    VardiffConfig vardiff;
    uint32_t inactivity_timeout_seconds{180};
    uint64_t nominal_hashrate{1000000000000ULL}; // 1 TH/s default nominal pool hashrate
    std::string identity{"stratum-pool"};
    std::string server_agent{"stratum-pool/0.1.0"};
    std::string user_agent{"stratum-pool/0.1.0"};
    double vardiff_min_diff{1.0};
    uint32_t magic = 0xD9B4BEF9; // defaults to Bitcoin Mainnet
    bool allow_non_standard_payouts{false};
    std::string state_file_path;
    std::string config_file_path;
    LogLevel log_level{LogLevel::INFO};
};


struct ObserverConfig {
    std::string upstream_host = "127.0.0.1";
    uint16_t upstream_port = 3332;
    Endpoint upstream_endpoint{Endpoint::parse("tcp://127.0.0.1:3332")};
    std::string bind_address = "0.0.0.0";
    uint16_t http_port = 8080;
    bool accept_shares = false;
    std::vector<std::string> allowed_origins;
    uint32_t magic = 0xD9B4BEF9; // defaults to Bitcoin Mainnet
    std::string identity{"stratum-observer"};
    bool allow_non_standard_payouts{false};
    std::string config_file_path;
    LogLevel log_level = LogLevel::INFO;
};

// ==============================================================================
// 3. Bitcoin Address & Payout Rule Helpers
// ==============================================================================

bool decode_bitcoin_address(const std::string& addr, std::vector<uint8_t>& script_pubkey, std::string& err_msg);
std::string encode_bitcoin_address(const std::vector<uint8_t>& script_pubkey, const std::string& hrp = "bc", bool is_testnet = false);
bool parse_payout_rule(const std::string& spec, PayoutRule& rule, std::string& err_msg);
bool calculate_server_payouts(
    uint64_t total_block_reward,
    const std::vector<PayoutRule>& rules,
    ServerPayoutPlan& plan,
    std::string& err_msg
);

struct MiningJobData;
void apply_server_policy(const ServerConfig& config, MiningJobData& job);

// ==============================================================================
// 4. Configuration Loaders (Unified INI & CLI)
// ==============================================================================

bool load_server_config(int argc, char* argv[], ServerConfig& config, std::string& err_msg);
bool load_failover_config(int argc, char* argv[], FailoverConfig& config, std::string& err_msg);
bool load_splitter_config(int argc, char* argv[], SplitterConfig& config, std::string& err_msg);
bool load_pool_config(int argc, char* argv[], PoolConfig& config, std::string& err_msg);
bool load_sv1_miner_gateway_config(int argc, char* argv[], Sv1MinerGatewayConfig& config, std::string& err_msg);
bool load_sv1_pool_proxy_config(int argc, char* argv[], Sv1PoolProxyConfig& config, std::string& err_msg);
bool load_observer_config(int argc, char* argv[], ObserverConfig& config, std::string& err_msg);

} // namespace stratum_local
