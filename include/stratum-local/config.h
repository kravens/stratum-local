#pragma once

#include "stratum-local/logging.h"

#include <string>
#include <vector>
#include <cstdint>
#include <optional>

namespace stratum_local {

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
    size_t val_cache_size = 1000;
    bool disallow_unallocated_funds = true;
    std::string graffiti;
    std::vector<PayoutRule> payouts;
    std::string config_file_path; // path if loaded from file
    LogLevel log_level = LogLevel::INFO;
    uint32_t template_expiry_seconds = 60; // Max age in seconds to retain same-tip templates (default 60s)
    int64_t fee_threshold = 50000; // Minimum mempool fee increase in sats to trigger new block template (default: 50000)
    uint32_t workers = 1; // Number of SO_REUSEPORT worker reactor threads (default: 1)
    uint32_t block_reserved_weight = 8000; // Coinbase weight reservation in Weight Units (default: 8000, min: 2000, max: 4000000)

    // Mining Difficulty & Hashrate Policy (micro-miner pool support)
    double target_share_interval_s = 10.0; // Desired share cadence in seconds (default: 10.0s)
    double min_difficulty = 1.0; // Valid PoW threshold & vardiff floor (default: 1.0)
    std::optional<double> initial_difficulty; // Initial difficulty for undeclared workers
    uint64_t max_hashrate = 0; // 0 = unlimited, otherwise maximum allowed worker hashrate in H/s
    double max_difficulty = 1e15; // Vardiff difficulty ceiling (default: 1e15)
    uint32_t inactivity_timeout_seconds = 180; // Inactivity disconnect timeout in seconds (default: 180s)

    // Multicast job distribution (BIP Section A.2)
    bool enable_multicast = false;
    std::string mcast_group = "239.255.33.32";
    uint16_t mcast_port = 3332;
    uint8_t mcast_ttl = 1;


    // Companion HTTP REST & JSON Observability Stream (BIP Appendix C)
    uint16_t http_port = 8080; // 0 to disable
    bool enable_json_mining = false; // default false (broadcast-only)
    std::vector<std::string> allowed_origins; // CSWSH whitelist
};

/**
 * Decodes a Bitcoin address (Bech32 P2WPKH/P2WSH, Bech32m P2TR, Base58Check P2PKH/P2SH)
 * across mainnet, testnet, and regtest into its corresponding scriptPubKey bytes.
 */
bool decode_bitcoin_address(const std::string& addr, std::vector<uint8_t>& script_pubkey, std::string& err_msg);

/**
 * Encodes a scriptPubKey back into its canonical Bitcoin address string
 * (Bech32 P2WPKH/P2WSH, Bech32m P2TR, Base58Check P2PKH/P2SH).
 */
std::string encode_bitcoin_address(const std::vector<uint8_t>& script_pubkey, const std::string& hrp = "bc", bool is_testnet = false);

/**
 * Parses a payout rule string with syntax:
 *   <address>[:<spec>]
 * Spec formats:
 *   "100bps" or "100" -> 100 basis points (1.0%)
 *   "10000ppm"        -> 10,000 ppm (1.0%)
 *   "1.5%"            -> 15,000 ppm (1.5%)
 *   "50000sat"        -> 50,000 satoshis fixed
 * If no spec is given, defaults to 10,000 bps (100% full solo cold storage).
 */
bool parse_payout_rule(const std::string& spec, PayoutRule& rule, std::string& err_msg);

/**
 * Calculates server TxOuts to inject into required_outputs and the net block reward
 * remaining for miners. Handles integer division remainders and dust limits.
 */
bool calculate_server_payouts(
    uint64_t total_block_reward,
    const std::vector<PayoutRule>& rules,
    ServerPayoutPlan& plan,
    std::string& err_msg
);

/**
 * Parses configuration from INI config file (stratum-local.conf) and CLI arguments.
 * CLI arguments override config file values.
 * Returns true if successful, false if fatal error (e.g. invalid address or bad file).
 */
bool load_server_config(int argc, char* argv[], ServerConfig& config, std::string& err_msg);

struct MiningJobData;

/**
 * Applies server-configured graffiti and payout rules to a MiningJobData template,
 * prepending server payout outputs before required consensus outputs (OP_RETURN)
 * and updating unallocated_sats, block_reward_remaining, graffiti_budget, and coinbase_weight_budget.
 */
void apply_server_policy(const ServerConfig& config, MiningJobData& job);

} // namespace stratum_local


