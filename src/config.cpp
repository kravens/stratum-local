#include "stratum-local/config.h"
#include "stratum-local/common.h"
#include "script_builder.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <cstdlib>

namespace stratum_local {

namespace {

std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

} // anonymous namespace

// ==============================================================================
// Public API Implementations
// ==============================================================================

bool decode_bitcoin_address(const std::string& addr, std::vector<uint8_t>& script_pubkey, std::string& err_msg) {
    std::string clean = trim(addr);
    if (clean.empty()) {
        err_msg = "empty address";
        return false;
    }

    uint8_t script_buf[MAX_SCRIPTPUBKEY_LEN];
    size_t script_len = 0;
    if (address_to_scriptpubkey(clean.c_str(), script_buf, &script_len) == 0 && script_len > 0) {
        script_pubkey.assign(script_buf, script_buf + script_len);
        return true;
    }

    err_msg = "unrecognized address format or bad checksum: " + clean;
    return false;
}

std::string encode_bitcoin_address(const std::vector<uint8_t>& script_pubkey, const std::string& hrp, bool is_testnet) {
    if (script_pubkey.empty()) return "";
    char out[MAX_ADDRESS_STRING_LEN] = {0};
    scriptpubkey_to_address(script_pubkey.data(), script_pubkey.size(), out, sizeof(out), hrp.c_str(), is_testnet);
    return std::string(out);
}

bool parse_payout_rule(const std::string& spec_str, PayoutRule& rule, std::string& err_msg) {
    std::string trimmed = trim(spec_str);
    if (trimmed.empty()) {
        err_msg = "empty payout rule";
        return false;
    }

    size_t colon_pos = trimmed.find(':');
    std::string addr_part;
    std::string spec_part;

    if (colon_pos == std::string::npos) {
        addr_part = trimmed;
        spec_part = ""; // default 100%
    } else {
        addr_part = trim(trimmed.substr(0, colon_pos));
        spec_part = trim(trimmed.substr(colon_pos + 1));
    }

    rule.address = addr_part;
    if (!decode_bitcoin_address(addr_part, rule.script_pubkey, err_msg)) {
        return false;
    }

    if (spec_part.empty() || spec_part == "100%" || spec_part == "10000bps" || spec_part == "1000000ppm") {
        rule.type = PayoutType::BASIS_POINTS;
        rule.value = 10000; // 100%
        return true;
    }

    std::string lower_spec = spec_part;
    std::transform(lower_spec.begin(), lower_spec.end(), lower_spec.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (lower_spec.ends_with("bps")) {
        std::string num = lower_spec.substr(0, lower_spec.size() - 3);
        rule.type = PayoutType::BASIS_POINTS;
        rule.value = std::stoull(num);
        if (rule.value > 10000) {
            err_msg = "basis points cannot exceed 10000 (100%): " + spec_part;
            return false;
        }
        return true;
    }

    if (lower_spec.ends_with("ppm")) {
        std::string num = lower_spec.substr(0, lower_spec.size() - 3);
        rule.type = PayoutType::PPM;
        rule.value = std::stoull(num);
        if (rule.value > 1000000) {
            err_msg = "ppm cannot exceed 1000000 (100%): " + spec_part;
            return false;
        }
        return true;
    }

    if (lower_spec.ends_with("%")) {
        std::string num = lower_spec.substr(0, lower_spec.size() - 1);
        double pct = std::stod(num);
        if (pct < 0.0 || pct > 100.0) {
            err_msg = "percentage out of range [0, 100]: " + spec_part;
            return false;
        }
        rule.type = PayoutType::PPM;
        rule.value = static_cast<uint64_t>(std::round(pct * 10000.0)); // 1% = 10,000 ppm
        return true;
    }

    if (lower_spec.ends_with("sat") || lower_spec.ends_with("sats")) {
        size_t sat_pos = lower_spec.find("sat");
        std::string num = lower_spec.substr(0, sat_pos);
        rule.type = PayoutType::FIXED_SATS;
        rule.value = std::stoull(num);
        return true;
    }

    // Bare number: if <= 10000, treat as bps; otherwise treat as fixed satoshis
    try {
        uint64_t val = std::stoull(lower_spec);
        if (val <= 10000) {
            rule.type = PayoutType::BASIS_POINTS;
            rule.value = val;
        } else {
            rule.type = PayoutType::FIXED_SATS;
            rule.value = val;
        }
        return true;
    } catch (...) {
        err_msg = "unrecognized payout spec: " + spec_part;
        return false;
    }
}

bool calculate_server_payouts(
    uint64_t total_block_reward,
    const std::vector<PayoutRule>& rules,
    ServerPayoutPlan& plan,
    std::string& err_msg
) {
    plan.server_txouts.clear();
    plan.total_server_sats = 0;
    plan.miner_remaining_sats = total_block_reward;

    if (rules.empty()) {
        return true;
    }

    // 1. First pass: fixed satoshis
    uint64_t fixed_sats_total = 0;
    for (const auto& r : rules) {
        if (r.type == PayoutType::FIXED_SATS) {
            fixed_sats_total += r.value;
        }
    }

    if (fixed_sats_total > total_block_reward) {
        err_msg = "fixed server payouts (" + std::to_string(fixed_sats_total) + " sats) exceed total block reward (" + std::to_string(total_block_reward) + " sats)";
        return false;
    }

    uint64_t remaining_for_pct = total_block_reward - fixed_sats_total;

    // 2. Sum up percentage rules normalized to PPM (100 bps = 10,000 ppm)
    uint64_t total_ppm = 0;
    int pct_rule_count = 0;
    int last_pct_idx = -1;

    for (size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].type == PayoutType::BASIS_POINTS) {
            total_ppm += rules[i].value * 100;
            pct_rule_count++;
            last_pct_idx = static_cast<int>(i);
        } else if (rules[i].type == PayoutType::PPM) {
            total_ppm += rules[i].value;
            pct_rule_count++;
            last_pct_idx = static_cast<int>(i);
        }
    }

    if (total_ppm > 1000000) {
        err_msg = "total percentage payouts (" + std::to_string(total_ppm) + " ppm) exceed 100%";
        return false;
    }

    bool is_full_solo_payout = (total_ppm == 1000000);
    uint64_t allocated_pct_sats = 0;

    // 3. Compute satoshis for each output and construct standard TxOuts
    for (size_t i = 0; i < rules.size(); ++i) {
        const auto& r = rules[i];
        uint64_t sats = 0;

        if (r.type == PayoutType::FIXED_SATS) {
            sats = r.value;
        } else {
            uint64_t rule_ppm = (r.type == PayoutType::BASIS_POINTS) ? (r.value * 100) : r.value;
            if (is_full_solo_payout && static_cast<int>(i) == last_pct_idx) {
                // Last percentage rule absorbs any integer truncation remainder
                sats = remaining_for_pct - allocated_pct_sats;
            } else {
                // Use 128-bit integer to prevent overflow
                __extension__ typedef unsigned __int128 uint128_t;
                uint128_t product = static_cast<uint128_t>(remaining_for_pct) * rule_ppm;
                sats = static_cast<uint64_t>(product / 1000000);
                allocated_pct_sats += sats;
            }
        }

        // Dust threshold check (546 for P2PKH/P2WPKH, 330 for P2TR)
        uint64_t dust_limit = (r.script_pubkey.size() == 34 && r.script_pubkey[0] == 0x51) ? 330 : 546;
        if (sats < dust_limit) {
            err_msg = "payout for address " + r.address + " (" + std::to_string(sats) + " sats) is below dust limit (" + std::to_string(dust_limit) + " sats)";
            return false;
        }

        // Serialize Bitcoin TxOut: [8 bytes amount LE] || [CompactSize spk_len] || [spk]
        std::vector<uint8_t> txout;
        txout.reserve(8 + 9 + r.script_pubkey.size());
        for (int b = 0; b < 8; ++b) {
            txout.push_back(static_cast<uint8_t>((sats >> (8 * b)) & 0xff));
        }
        write_compact_size(r.script_pubkey.size(), txout);
        txout.insert(txout.end(), r.script_pubkey.begin(), r.script_pubkey.end());

        plan.server_txouts.push_back(std::move(txout));
        plan.total_server_sats += sats;
    }

    if (plan.total_server_sats > total_block_reward) {
        err_msg = "total server payouts exceed block reward";
        return false;
    }

    plan.miner_remaining_sats = total_block_reward - plan.total_server_sats;
    return true;
}

bool load_server_config(int argc, char* argv[], ServerConfig& config, std::string& err_msg) {
    // 1. Locate explicit or default config file
    std::string conf_path;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--conf" && i + 1 < argc) {
            conf_path = argv[++i];
        } else if (arg.rfind("--conf=", 0) == 0) {
            conf_path = arg.substr(7);
        }
    }

    bool conf_explicit = !conf_path.empty();
    if (!conf_explicit) {
        // Try current working directory ./stratum-local.conf
        std::ifstream test_local("stratum-local.conf");
        if (test_local.good()) {
            conf_path = "stratum-local.conf";
        } else {
            // Try ~/.stratum-local/stratum-local.conf
            const char* home = std::getenv("HOME");
            if (home) {
                std::string home_conf = std::string(home) + "/.stratum-local/stratum-local.conf";
                std::ifstream test_home(home_conf);
                if (test_home.good()) {
                    conf_path = home_conf;
                }
            }
        }
    }

    // 2. Parse config file if present
    if (!conf_path.empty()) {
        std::ifstream file(conf_path);
        if (!file.is_open()) {
            if (conf_explicit) {
                err_msg = "unable to open specified config file: " + conf_path;
                return false;
            }
        } else {
            config.config_file_path = conf_path;
            std::string line;
            int lineno = 0;
            while (std::getline(file, line)) {
                lineno++;
                std::string t = trim(line);
                if (t.empty() || t[0] == '#' || t[0] == ';') continue;
                if (t.front() == '[' && t.back() == ']') continue; // ignore section headers

                size_t eq_pos = t.find('=');
                if (eq_pos == std::string::npos) continue;

                std::string key = trim(t.substr(0, eq_pos));
                std::string val = trim(t.substr(eq_pos + 1));
                // Strip optional surrounding quotes
                if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') || (val.front() == '\'' && val.back() == '\''))) {
                    val = val.substr(1, val.size() - 2);
                }

                if (key == "ipc_sock" || key == "socket_path") {
                    config.socket_path = val;
                } else if (key == "port" || key == "tcp_port" || key == "listen_port") {
                    config.tcp_port = static_cast<uint16_t>(std::stoi(val));
                } else if (key == "val_cache_size") {
                    config.val_cache_size = static_cast<size_t>(std::stoul(val));
                } else if (key == "allow_unallocated_funds") {
                    config.disallow_unallocated_funds = !(val == "true" || val == "1");
                } else if (key == "disallow_unallocated_funds") {
                    config.disallow_unallocated_funds = (val == "true" || val == "1");
                } else if (key == "graffiti") {
                    config.graffiti = val;
                } else if (key == "mcast" || key == "enable_multicast") {
                    config.enable_multicast = (val == "true" || val == "1" || val == "yes");
                } else if (key == "mcast_group") {
                    auto c_pos = val.rfind(':');
                    if (c_pos != std::string::npos) {
                        config.mcast_group = val.substr(0, c_pos);
                        config.mcast_port = static_cast<uint16_t>(std::stoi(val.substr(c_pos + 1)));
                    } else {
                        config.mcast_group = val;
                    }
                } else if (key == "mcast_port") {
                    config.mcast_port = static_cast<uint16_t>(std::stoi(val));
                } else if (key == "mcast_ttl") {
                    config.mcast_ttl = static_cast<uint8_t>(std::stoi(val));
                } else if (key == "tls" || key == "enable_tls") {
                    config.enable_tls = (val == "true" || val == "1" || val == "yes");
                } else if (key == "tls_port") {
                    config.tls_port = static_cast<uint16_t>(std::stoi(val));
                } else if (key == "tls_cert" || key == "tls_cert_path") {
                    config.tls_cert_path = val;
                    config.enable_tls = true;
                } else if (key == "tls_key" || key == "tls_key_path") {
                    config.tls_key_path = val;
                    config.enable_tls = true;
                } else if (key == "http_port") {
                    config.http_port = static_cast<uint16_t>(std::stoi(val));
                } else if (key == "enable_json_mining") {
                    config.enable_json_mining = (val == "true" || val == "1" || val == "yes");
                } else if (key == "allowed_origins") {
                    std::stringstream ss(val);
                    std::string item;
                    while (std::getline(ss, item, ',')) {
                        std::string trimmed_item = trim(item);
                        if (!trimmed_item.empty()) {
                            config.allowed_origins.push_back(trimmed_item);
                        }
                    }
                } else if (key == "payout" || key == "payout_address") {
                    PayoutRule rule;
                    if (!parse_payout_rule(val, rule, err_msg)) {
                        err_msg = "config file line " + std::to_string(lineno) + ": " + err_msg;
                        return false;
                    }
                    config.payouts.push_back(std::move(rule));
                }
            }
        }
    }

    // 3. Parse and apply CLI argument overrides
    bool payout_cli_specified = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--ipc-sock" && i + 1 < argc) {
            config.socket_path = argv[++i];
        } else if (arg.rfind("--ipc-sock=", 0) == 0) {
            config.socket_path = arg.substr(11);
        } else if ((arg == "--port" || arg == "--tcp-port" || arg == "--ws-port") && i + 1 < argc) {
            config.tcp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg.rfind("--port=", 0) == 0) {
            config.tcp_port = static_cast<uint16_t>(std::stoi(arg.substr(7)));
        } else if (arg.rfind("--tcp-port=", 0) == 0) {
            config.tcp_port = static_cast<uint16_t>(std::stoi(arg.substr(11)));
        } else if (arg.rfind("--ws-port=", 0) == 0) {
            config.tcp_port = static_cast<uint16_t>(std::stoi(arg.substr(10)));
        } else if (arg == "--val-cache-size" && i + 1 < argc) {
            config.val_cache_size = static_cast<size_t>(std::stoul(argv[++i]));
        } else if (arg.rfind("--val-cache-size=", 0) == 0) {
            config.val_cache_size = static_cast<size_t>(std::stoul(arg.substr(17)));
        } else if (arg == "--allow-unallocated-funds") {
            config.disallow_unallocated_funds = false;
        } else if (arg == "--disallow-unallocated-funds") {
            config.disallow_unallocated_funds = true;
        } else if (arg == "--graffiti" && i + 1 < argc) {
            config.graffiti = argv[++i];
        } else if (arg.rfind("--graffiti=", 0) == 0) {
            config.graffiti = arg.substr(11);
        } else if (arg == "--mcast" || arg == "--enable-mcast") {
            config.enable_multicast = true;
        } else if (arg == "--no-mcast" || arg == "--disable-mcast") {
            config.enable_multicast = false;
        } else if (arg == "--mcast-group" && i + 1 < argc) {
            std::string mg = argv[++i];
            auto c_pos = mg.rfind(':');
            if (c_pos != std::string::npos) {
                config.mcast_group = mg.substr(0, c_pos);
                config.mcast_port = static_cast<uint16_t>(std::stoi(mg.substr(c_pos + 1)));
            } else {
                config.mcast_group = mg;
            }
            config.enable_multicast = true;
        } else if (arg.rfind("--mcast-group=", 0) == 0) {
            std::string mg = arg.substr(14);
            auto c_pos = mg.rfind(':');
            if (c_pos != std::string::npos) {
                config.mcast_group = mg.substr(0, c_pos);
                config.mcast_port = static_cast<uint16_t>(std::stoi(mg.substr(c_pos + 1)));
            } else {
                config.mcast_group = mg;
            }
            config.enable_multicast = true;
        } else if (arg == "--mcast-ttl" && i + 1 < argc) {
            config.mcast_ttl = static_cast<uint8_t>(std::stoi(argv[++i]));
        } else if (arg.rfind("--mcast-ttl=", 0) == 0) {
            config.mcast_ttl = static_cast<uint8_t>(std::stoi(arg.substr(12)));
        } else if (arg == "--tls" || arg == "--enable-tls") {
            config.enable_tls = true;
        } else if (arg == "--no-tls" || arg == "--disable-tls") {
            config.enable_tls = false;
        } else if (arg == "--tls-port" && i + 1 < argc) {
            config.tls_port = static_cast<uint16_t>(std::stoi(argv[++i]));
            config.enable_tls = true;
        } else if (arg.rfind("--tls-port=", 0) == 0) {
            config.tls_port = static_cast<uint16_t>(std::stoi(arg.substr(11)));
            config.enable_tls = true;
        } else if (arg == "--tls-cert" && i + 1 < argc) {
            config.tls_cert_path = argv[++i];
            config.enable_tls = true;
        } else if (arg.rfind("--tls-cert=", 0) == 0) {
            config.tls_cert_path = arg.substr(11);
            config.enable_tls = true;
        } else if (arg == "--tls-key" && i + 1 < argc) {
            config.tls_key_path = argv[++i];
            config.enable_tls = true;
        } else if (arg.rfind("--tls-key=", 0) == 0) {
            config.tls_key_path = arg.substr(10);
            config.enable_tls = true;
        } else if (arg == "--payout" && i + 1 < argc) {
            if (!payout_cli_specified) {
                config.payouts.clear(); // CLI overrides config file payouts
                payout_cli_specified = true;
            }
            PayoutRule rule;
            if (!parse_payout_rule(argv[++i], rule, err_msg)) {
                return false;
            }
            config.payouts.push_back(std::move(rule));
        } else if (arg.rfind("--payout=", 0) == 0) {
            if (!payout_cli_specified) {
                config.payouts.clear();
                payout_cli_specified = true;
            }
            PayoutRule rule;
            if (!parse_payout_rule(arg.substr(9), rule, err_msg)) {
                return false;
            }
            config.payouts.push_back(std::move(rule));
        } else if (arg == "--http-port" && i + 1 < argc) {
            config.http_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg.rfind("--http-port=", 0) == 0) {
            config.http_port = static_cast<uint16_t>(std::stoi(arg.substr(12)));
        } else if (arg == "--enable-json-mining") {
            config.enable_json_mining = true;
        } else if (arg == "--no-json-mining" || arg == "--disable-json-mining") {
            config.enable_json_mining = false;
        } else if (arg == "--allowed-origins" && i + 1 < argc) {
            std::string list = argv[++i];
            std::stringstream ss(list);
            std::string item;
            while (std::getline(ss, item, ',')) {
                std::string trimmed_item = trim(item);
                if (!trimmed_item.empty()) {
                    config.allowed_origins.push_back(trimmed_item);
                }
            }
        } else if (arg.rfind("--allowed-origins=", 0) == 0) {
            std::string list = arg.substr(18);
            std::stringstream ss(list);
            std::string item;
            while (std::getline(ss, item, ',')) {
                std::string trimmed_item = trim(item);
                if (!trimmed_item.empty()) {
                    config.allowed_origins.push_back(trimmed_item);
                }
            }
        }
    }

    return true;
}

} // namespace stratum_local
