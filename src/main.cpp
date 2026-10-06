#include "stratum-local/tcp_server.h"
#include "stratum-local/http_server.h"
#include "stratum-local/multicast.h"
#include "stratum-local/tls.h"
#include "stratum-local/mining_client.h"
#include "stratum-local/common.h"
#include "stratum-local/config.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>

#include <iostream>
#include <thread>
#include <atomic>
#include <csignal>
#include <chrono>
#include <vector>
#include <deque>
#include <future>
#include <mutex>
#include <condition_variable>
#include <map>
#include <unordered_set>

namespace {

std::atomic<bool> g_running{true};

std::atomic<uint64_t> g_total_shares_accepted{0};
std::atomic<uint64_t> g_total_shares_rejected{0};
std::atomic<uint32_t> g_last_tip_height{0};

void handle_signal(int) {
    g_running.store(false);
}

struct ValidationTask {
    std::string val_key_hex;
    std::vector<uint8_t> block;
    std::shared_ptr<std::promise<stratum_local::CheckBlockResult>> promise{nullptr};
};

struct SubmissionTask {
    uint64_t job_id{0};
    uint32_t height{0};
    uint32_t version{0};
    uint32_t timestamp{0};
    uint32_t nonce{0};
    std::vector<uint8_t> coinbase;
    std::shared_ptr<std::promise<bool>> promise;
    uint32_t attempts{0};
    std::chrono::steady_clock::time_point first_attempt{};
    std::chrono::steady_clock::time_point next_attempt{};
};

std::vector<uint8_t> serialize_job(const stratum_local::MiningJobData& job) {
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto mjob = root.initMiningJob();

    // --- 1. Job Control & Dispatch ---
    mjob.setJobId(job.job_id);
    mjob.setVersionRollingMask(0x1fffe000);

    // --- 2. Candidate Coinbase Assembly (Leaf 0) ---
    mjob.setScriptSigHead(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.script_sig_head.data()), job.script_sig_head.size()));
    mjob.setCoinbaseSequence(job.coinbase_sequence);
    auto req_outs = mjob.initRequiredOutputs(static_cast<uint32_t>(job.required_outputs.size()));
    for (size_t i = 0; i < job.required_outputs.size(); ++i) {
        req_outs.set(static_cast<uint32_t>(i), kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.required_outputs[i].data()), job.required_outputs[i].size()));
    }
    mjob.setCoinbaseLockTime(job.coinbase_lock_time);

    // --- 3. Merkle Root Construction ---
    auto merkle_path = mjob.initMerklePath(static_cast<uint32_t>(job.merkle_path.size()));
    for (size_t i = 0; i < job.merkle_path.size(); ++i) {
        merkle_path.set(static_cast<uint32_t>(i), kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.merkle_path[i].data()), 32));
    }

    // --- 4. Block Header Consensus Fields (80-Byte Block Header) ---
    mjob.setVersion(job.version);
    mjob.setPrevHash(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.prev_hash.data()), 32));
    mjob.setNtime(job.ntime);
    mjob.setNbits(job.nbits);

    // --- 5. Block Template Telemetry & Reward Accounting ---
    mjob.setHeight(job.height);
    mjob.setTotalRewardSats(job.total_reward_sats);
    mjob.setFeesSats(job.fees_sats);
    mjob.setUnallocatedRewardSats(static_cast<uint64_t>(job.block_reward_remaining > 0 ? job.block_reward_remaining : 0));
    mjob.setTxCount(job.tx_count);

    auto flat = capnp::messageToFlatArray(msg);
    auto bytes = flat.asBytes();
    return std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(bytes.begin()), reinterpret_cast<const uint8_t*>(bytes.end()));
}

} // anonymous namespace

int main(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h" || arg == "-help") {
            std::cout << "Usage: stratum-locald [options]\n\n"
                      << "Configuration File (Bitcoin Core INI style):\n"
                      << "  -c, -conf, --conf, --config <path>  Path to configuration file\n"
                      << "                                      (default search: ./stratum-local.conf,\n"
                      << "                                       ~/.stratum-local/stratum-local.conf,\n"
                      << "                                       /etc/stratum-local/stratum-local.conf,\n"
                      << "                                       /etc/stratum-local.conf)\n\n"
                      << "Chain / Network Selection:\n"
                      << "  -chain=<name>                Use network chain <name> (main, test, signet, regtest)\n"
                      << "  -regtest, --regtest          Enter regression test mode (chain=regtest)\n"
                      << "  -testnet, --testnet          Use the test chain (chain=test)\n"
                      << "  -signet, --signet            Use the signet chain (chain=signet)\n\n"
                      << "Options (support both -opt and --opt, = and space):\n"
                      << "  -bind, --bind <address>      IP address to bind all listeners (default: 0.0.0.0)\n"
                      << "  -ipc-sock <path>             Path to Bitcoin Core UNIX domain IPC socket (default: /run/bitcoind/mining.sock)\n"
                      << "  -port <port>                 Direct Framed TCP server port (default: 8336)\n"
                      << "  -val-cache-size <count>      Maximum number of validated payout scripts to cache (default: 1000)\n"
                      << "  -allow-unallocated-funds     Allow shares that leave unallocated block rewards (default: false)\n"
                      << "  -disallow-unallocated-funds  Disallow shares that leave unallocated block rewards (default: true)\n"
                      << "  -graffiti <text>             Server graffiti text appended to scriptSig prefix\n"
                      << "  -mcast, --mcast              Enable UDP multicast job distribution (BIP Section A.2)\n"
                      << "  -no-mcast, --no-mcast        Disable UDP multicast job distribution (default)\n"
                      << "  -mcast-group <ip[:port]>     Multicast group IP and optional port (default: 239.255.83.36:8336)\n"
                      << "  -mcast-ttl <ttl>             Multicast TTL (default: 1)\n"
                      << "  -tls, --tls                  Enable Direct Framed TCP over TLS (stratum+tcps://, default: false)\n"
                      << "  -no-tls, --no-tls            Disable Direct Framed TCP over TLS (default)\n"
                      << "  -tls-port <port>             Direct Framed TCP TLS server port (default: 8337)\n"
                      << "  -tls-cert <path>             Path to TLS certificate PEM file (optional, auto-generated if omitted)\n"
                      << "  -tls-key <path>              Path to TLS private key PEM file (optional, auto-generated if omitted)\n"
                      << "  -http-port <port>            Companion HTTP / WebSocket server port (default: 8338, 0 disables)\n"
                      << "  -enable-json-mining          Permit share submissions over /ws/json (default: disabled/broadcast-only)\n"
                      << "  -allowed-origins <domains>   Comma-separated whitelist of allowed CSWSH origins (e.g. umbrel.lan,example.com)\n"
                      << "  -payout <address>[:spec]     Server payout rule (e.g. bc1q...:100bps, bc1q...:50000sat, bc1q...)\n"
                      << "  -log-level <level>           Log level: trace, debug, info, warn, error, off (default: info)\n"
                      << "  -v, --verbose                Verbose logging (alias for -log-level debug)\n"
                      << "  -q, --quiet                  Quiet logging (alias for -log-level warn)\n"
                      << "  -workers <n>                 Number of SO_REUSEPORT worker reactor threads (default: 1, 0 for auto)\n"
                      << "  -help, --help                Display this help\n";
            return 0;
        }
    }

    stratum_local::ServerConfig config;
    std::string err_msg;
    if (!stratum_local::load_server_config(argc, argv, config, err_msg)) {
        SL_LOG_ERROR("[CONFIG ERROR] " << err_msg);
        return 1;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::string sha_impl = stratum_local::init_crypto();

    if (config.log_level <= stratum_local::LogLevel::INFO) {
        std::cout << "==================================================" << std::endl;
        std::cout << " stratum-locald: Stratum Local Companion Daemon   " << std::endl;
        std::cout << "==================================================" << std::endl;
        std::cout << "  Chain / Network           : " << config.chain << std::endl;
        std::cout << "  Log Level                 : " << stratum_local::log_level_to_string(config.log_level) << std::endl;
        if (!config.config_file_path.empty()) {
            std::cout << "  Config File               : " << config.config_file_path << std::endl;
        }
        std::cout << "  Bind Address              : " << config.bind_address << std::endl;
        std::cout << "  Transport                 : Direct Framed TCP (stratum+tcp://)" << std::endl;
        std::cout << "  TCP Port                  : " << config.tcp_port << std::endl;
        if (config.enable_tls) {
            std::cout << "  TCP+TLS Port (tcps)       : " << config.tls_port << " (stratum+tcps://)" << std::endl;
        }
        if (config.http_port > 0) {
            std::cout << "  HTTP / WebSockets Port    : " << config.http_port << " (http://, ws://)" << std::endl;
            std::cout << "    * Binary WebSocket      : /ws/capnp (stratum-local.capnp.v1)" << std::endl;
            std::cout << "    * JSON WebSocket        : /ws/json (stratum-local.json.v1)" << std::endl;
            std::cout << "    * REST Job Polling      : /job.json" << std::endl;
            std::cout << "  JSON Mining Policy        : " << (config.enable_json_mining ? "ENABLED (shares accepted on /ws/json)" : "DISABLED (broadcast-only)") << std::endl;
            if (!config.allowed_origins.empty()) {
                std::cout << "  CSWSH Allowed Origins     : localhost, 127.0.0.1, *.local";
                for (const auto& o : config.allowed_origins) {
                    std::cout << ", " << o;
                }
                std::cout << std::endl;
            } else {
                std::cout << "  CSWSH Allowed Origins     : localhost, 127.0.0.1, *.local" << std::endl;
            }
        } else {
            std::cout << "  HTTP / WebSockets         : DISABLED" << std::endl;
        }
        if (config.enable_multicast) {
            std::cout << "  UDP Multicast             : ENABLED (" << config.mcast_group << ":" << config.mcast_port << ", TTL=" << static_cast<int>(config.mcast_ttl) << ")" << std::endl;
        } else {
            std::cout << "  UDP Multicast             : DISABLED" << std::endl;
        }
        std::cout << "  Bitcoin Core IPC          : " << config.socket_path << std::endl;
        std::cout << "  Template Expiry Window    : " << config.template_expiry_seconds << "s (same-tip lifetime)" << std::endl;
        std::cout << "  Validation Cache Capacity : " << config.val_cache_size << " scripts (LRU)" << std::endl;
        std::cout << "  Unallocated Funds         : " << (config.disallow_unallocated_funds ? "DISALLOWED (shares leaving unallocated funds rejected)" : "ALLOWED (unallocated funds permitted)") << std::endl;
        std::cout << "  SHA-256 Acceleration      : " << sha_impl << std::endl;
        std::cout << "  Workers                   : " << config.workers << (config.workers == 1 ? " (single reactor)" : " (SO_REUSEPORT multi-reactor)") << std::endl;
        if (!config.graffiti.empty()) {
            std::cout << "  Server Graffiti           : \"" << config.graffiti << "\"" << std::endl;
        }
        if (!config.payouts.empty()) {
            std::cout << "  Server Payouts (" << config.payouts.size() << ")        :" << std::endl;
            for (const auto& p : config.payouts) {
                std::cout << "    - " << p.address << " (";
                if (p.type == stratum_local::PayoutType::FIXED_SATS) {
                    std::cout << p.value << " sats fixed)";
                } else if (p.type == stratum_local::PayoutType::BASIS_POINTS) {
                    std::cout << (static_cast<double>(p.value) / 100.0) << "% / " << p.value << " bps)";
                } else {
                    std::cout << (static_cast<double>(p.value) / 10000.0) << "% / " << p.value << " ppm)";
                }
                std::cout << std::endl;
            }
        }
    }

    auto ioContext = kj::setupAsyncIo();
    auto& waitScope = ioContext.waitScope;
    auto& network = ioContext.provider->getNetwork();
    auto& timer = ioContext.provider->getTimer();

    auto shared_vardiff = std::make_shared<stratum_local::VardiffEngine>();

    struct WorkerReactor {
        uint32_t id{0};
        std::shared_ptr<stratum_local::StratumTcpServer> server;
        kj::Own<const kj::Executor> executor;
        std::thread thread;
    };
    std::vector<std::unique_ptr<WorkerReactor>> workers;

    stratum_local::StratumHttpServer httpServer(config.http_port, config.enable_json_mining, config.allowed_origins);
    httpServer.setNetworkMagic(stratum_local::get_network_magic(config.chain));
    httpServer.setStatsProvider([&workers, &httpServer]() -> stratum_local::ServerTelemetryStats {
        stratum_local::ServerTelemetryStats stats;
        size_t total_tcp_clients = 0;
        size_t total_active_workers = 0;
        double total_hashrate = 0.0;

        for (const auto& worker : workers) {
            total_tcp_clients += worker->server->activeClientCount();
            auto w_stats = worker->server->getMiningStats();
            total_active_workers += w_stats.active_workers;
            total_hashrate += w_stats.estimated_hashrate_h_s;
        }

        stats.active_tcp_clients = total_tcp_clients;
        stats.active_capnp_clients = httpServer.activeCapnpClientCount();
        stats.active_json_clients = httpServer.activeJsonClientCount();
        stats.active_ws_clients = stats.active_capnp_clients + stats.active_json_clients;
        stats.active_miners = stats.active_tcp_clients + stats.active_capnp_clients + (httpServer.isJsonMiningEnabled() ? stats.active_json_clients : 0);

        stats.estimated_hashrate_h_s = total_hashrate;
        stats.total_shares_accepted = g_total_shares_accepted.load(std::memory_order_relaxed);
        stats.total_shares_rejected = g_total_shares_rejected.load(std::memory_order_relaxed);
        stats.tip_height = g_last_tip_height.load(std::memory_order_relaxed);
        return stats;
    });
    stratum_local::MulticastBroadcaster mcast;
    if (config.enable_multicast) {
        if (!mcast.init(config.mcast_group, config.mcast_port, config.mcast_ttl)) {
            SL_LOG_WARN("[MCAST WARNING] Failed to initialize UDP multicast broadcaster on "
                        << config.mcast_group << ":" << config.mcast_port);
        } else {
            SL_LOG_INFO("[MCAST] UDP multicast broadcaster active on "
                        << config.mcast_group << ":" << config.mcast_port << " (TTL=" << static_cast<int>(config.mcast_ttl) << ")");
        }
    }

    std::mutex val_task_mutex;
    std::condition_variable val_cv;
    std::vector<ValidationTask> pending_validations;

    std::mutex sub_mutex;
    std::vector<SubmissionTask> pending_submissions;

    std::mutex jobs_mutex;
    std::map<uint64_t, stratum_local::MiningJobData> active_jobs;
    std::array<uint8_t, 32> active_tip_prev_hash{};

    std::mutex val_mutex;
    stratum_local::LruCache<std::string, stratum_local::ScriptValidationEntry> val_cache(config.val_cache_size);
    std::unordered_set<std::string> in_flight_keys;

    // Shared share submission verification conforming to BIP Sections 3 & 5
    auto process_share = [&](
        const stratum::capnp::SubmitShare::Reader& share,
        uint32_t session_id,
        const std::string& user_identity,
        const std::vector<uint8_t>& script_sig_body,
        std::array<uint8_t, 32>& session_target,
        stratum_local::VardiffSessionState* vardiff_state,
        double* out_share_diff = nullptr,
        std::string* out_share_hash_rpc = nullptr
    ) -> stratum_local::StratumTcpServer::ShareResult {
        auto vardiff = shared_vardiff;
        auto reject_share = [&](stratum::capnp::ShareStatus status, const std::string& reason, const std::string& detail = "") -> stratum_local::StratumTcpServer::ShareResult {
            g_total_shares_rejected.fetch_add(1, std::memory_order_relaxed);
            if (vardiff && vardiff_state) {
                vardiff->recordRejectedShare(*vardiff_state);
            }
            std::ostringstream ss;
            ss << "[SHARE REJECT] #" << share.getShareId()
               << " worker=" << user_identity
               << " reason=" << reason;
            if (!detail.empty()) {
                ss << " (" << detail << ")";
            }
            SL_LOG_WARN(ss.str());
            return {status, reason, false, std::nullopt};
        };

        uint64_t job_id = share.getJobId();
        stratum_local::MiningJobData job;
        {
            std::lock_guard<std::mutex> lock(jobs_mutex);
            auto it = active_jobs.find(job_id);
            if (it == active_jobs.end()) {
                return reject_share(stratum::capnp::ShareStatus::STALE_SHARE, "stale-job", "job=" + std::to_string(job_id));
            }
            if (it->second.prev_hash != active_tip_prev_hash) {
                return reject_share(stratum::capnp::ShareStatus::STALE_SHARE, "stale-prevhash", "job=" + std::to_string(job_id));
            }
            job = it->second;
        }

        // 1. ScriptSig Length Ceiling Check (BIP Section 1 & Section 7.1)
        auto miner_tail = share.getScriptSigTail();
        size_t script_sig_len = job.script_sig_head.size() + script_sig_body.size() + miner_tail.size();
        if (script_sig_len > 100) {
            return reject_share(stratum::capnp::ShareStatus::INVALID_COINBASE, "scriptsig-too-long", "len=" + std::to_string(script_sig_len) + " max=100");
        }

        // 2. BIP 320 Version Mask Check
        uint32_t version_mask = 0x1fffe000;
        if (((share.getVersion() ^ job.version) & ~version_mask) != 0) {
            return reject_share(stratum::capnp::ShareStatus::INVALID_VERSION, "invalid-version-mask");
        }

        // 3. nTime Bounds Check
        uint32_t now = static_cast<uint32_t>(time(nullptr));
        if (share.getNtime() < job.ntime) {
            return reject_share(stratum::capnp::ShareStatus::INVALID_TIME, "time-too-old", "ntime=" + std::to_string(share.getNtime()) + " min=" + std::to_string(job.ntime));
        }
        if (share.getNtime() > now + 7200) {
            return reject_share(stratum::capnp::ShareStatus::INVALID_TIME, "time-too-new", "ntime=" + std::to_string(share.getNtime()) + " max=" + std::to_string(now + 7200));
        }

        // 4. Extract and Validate Payout Outputs (Defensive Node Shielding)
        std::vector<std::vector<uint8_t>> payout_outputs;
        uint64_t payout_total_sats = 0;
        for (auto out_reader : share.getPayoutOutputs()) {
            std::vector<uint8_t> out_bytes(out_reader.begin(), out_reader.end());
            if (out_bytes.size() < 9) {
                return reject_share(stratum::capnp::ShareStatus::INVALID_COINBASE, "malformed-payout-output", "size=" + std::to_string(out_bytes.size()) + " < 9");
            }
            // Extract nValue (8 bytes LE)
            uint64_t n_val = 0;
            for (size_t i = 0; i < 8; ++i) {
                n_val |= static_cast<uint64_t>(out_bytes[i]) << (8 * i);
            }
            payout_total_sats += n_val;

            // ScriptPubKey length & Script {0} prohibition
            uint64_t spk_len = 0;
            size_t cs_len = 0;
            if (!stratum_local::read_compact_size(std::span<const uint8_t>(out_bytes.data() + 8, out_bytes.size() - 8), spk_len, cs_len)) {
                return reject_share(stratum::capnp::ShareStatus::INVALID_COINBASE, "malformed-payout-script");
            }
            if (spk_len == 0) {
                return reject_share(stratum::capnp::ShareStatus::INVALID_COINBASE, "script0-prohibited", "zero-length scriptPubKey");
            }
            if (8 + cs_len + spk_len != out_bytes.size()) {
                return reject_share(stratum::capnp::ShareStatus::INVALID_COINBASE, "payout-output-size-mismatch");
            }
            payout_outputs.push_back(std::move(out_bytes));
        }

        // Reward bounds check
        uint64_t unallocated_reward = static_cast<uint64_t>(job.block_reward_remaining > 0 ? job.block_reward_remaining : 0);
        if (payout_total_sats > unallocated_reward) {
            return reject_share(stratum::capnp::ShareStatus::INVALID_COINBASE, "reward-overclaim", "claimed=" + std::to_string(payout_total_sats) + " available=" + std::to_string(unallocated_reward) + " sats");
        }
        if (config.disallow_unallocated_funds && payout_total_sats < unallocated_reward) {
            return reject_share(stratum::capnp::ShareStatus::INVALID_COINBASE, "unallocated-funds-prohibited", "claimed=" + std::to_string(payout_total_sats) + " available=" + std::to_string(unallocated_reward) + " sats");
        }

        // 5. Construct Candidate Legacy Coinbase and compute Merkle Root
        std::vector<uint8_t> tail_vec(miner_tail.begin(), miner_tail.end());
        auto legacy_cb = stratum_local::assemble_legacy_coinbase(
            job.script_sig_head,
            script_sig_body,
            tail_vec,
            payout_outputs,
            job.required_outputs,
            job.coinbase_sequence,
            job.coinbase_lock_time
        );

        auto cb_txid = stratum_local::sha256d(legacy_cb);
        auto merkle_root = stratum_local::fold_merkle_root(cb_txid, job.merkle_path);

        // 6. Assemble 80-byte header and compute hash
        auto header = stratum_local::assemble_block_header(
            share.getVersion(),
            job.prev_hash,
            merkle_root,
            share.getNtime(),
            job.nbits,
            share.getNonce()
        );

        auto header_hash = stratum_local::sha256d(header);

        // 7. Verify Proof-of-Work against Worker Target (with grace period) or Global Network Target
        auto net_target = stratum_local::target_from_nbits(job.nbits);
        bool meets_worker = false;
        if (vardiff && vardiff_state) {
            meets_worker = vardiff->checkShareTarget(*vardiff_state, header_hash, net_target);
        } else {
            meets_worker = stratum_local::check_target(header_hash, session_target);
        }
        bool meets_network = stratum_local::check_target(header_hash, net_target);
        if (!meets_worker && !meets_network) {
            double net_diff = stratum_local::difficulty_from_target(net_target);
            double diff_calc = stratum_local::difficulty_from_target(header_hash);
            double target_diff = (vardiff && vardiff_state) ? vardiff_state->current_difficulty : stratum_local::difficulty_from_target(session_target);
            bool is_pow_failure = (net_diff >= 1.0) ? (diff_calc < 1.0) : (diff_calc < net_diff * 0.1);
            if (is_pow_failure) {
                return reject_share(stratum::capnp::ShareStatus::LOW_DIFFICULTY, "pow-failure", "share_diff=" + stratum_local::format_difficulty(diff_calc) + " < 1.0 cut-off");
            }

            return reject_share(stratum::capnp::ShareStatus::LOW_DIFFICULTY, "low-difficulty", "share_diff=" + stratum_local::format_difficulty(diff_calc) + " < target=" + stratum_local::format_difficulty(target_diff));
        }

        // 8. Assemble Extended Witness Coinbase for node verification / solution relay
        auto extended_cb = stratum_local::assemble_extended_coinbase(
            job.script_sig_head,
            script_sig_body,
            tail_vec,
            payout_outputs,
            job.required_outputs,
            job.witness_reserved,
            job.coinbase_sequence,
            job.coinbase_lock_time
        );

        // 9. Consensus Pre-Validation Caching (ScriptPubKey Invariant Caching)
        auto val_key = stratum_local::compute_payout_script_key(payout_outputs);
        std::string val_key_hex = stratum_local::to_hex(val_key);

        {
            std::lock_guard<std::mutex> lock(val_mutex);
            stratum_local::ScriptValidationEntry cached_entry;
            if (val_cache.get(val_key_hex, cached_entry)) {
                if (!cached_entry.valid || cached_entry.status == stratum_local::ScriptValidationStatus::INVALID) {
                    return reject_share(stratum::capnp::ShareStatus::INVALID_COINBASE, "consensus-invalid", cached_entry.reason);
                }
            } else if (in_flight_keys.find(val_key_hex) == in_flight_keys.end()) {
                in_flight_keys.insert(val_key_hex);

                auto candidate_raw_block = stratum_local::assemble_raw_block(
                    header,
                    job.total_tx_count,
                    extended_cb,
                    job.raw_template_block,
                    job.vtx1_offset
                );

                {
                    std::lock_guard<std::mutex> lock_task(val_task_mutex);
                    pending_validations.push_back({val_key_hex, std::move(candidate_raw_block), nullptr});
                }
                val_cv.notify_one();
            }
        }

        // 10. Check if Share Meets Global Network Target and evaluate Vardiff retarget
        std::optional<std::array<uint8_t, 32>> new_target_opt;
        if (vardiff && vardiff_state) {
            new_target_opt = vardiff->recordShare(*vardiff_state, net_target);
            if (new_target_opt.has_value()) {
                session_target = *new_target_opt;
                SL_LOG_DEBUG("[VARDIFF] Worker " << user_identity << " (session " << session_id
                             << ") retargeted to diff " << stratum_local::format_difficulty(vardiff_state->current_difficulty));
            }
        }

        double share_diff = stratum_local::difficulty_from_target(header_hash);
        double target_diff = (vardiff && vardiff_state) ? vardiff_state->current_difficulty : stratum_local::difficulty_from_target(session_target);

        if (out_share_diff) {
            *out_share_diff = share_diff;
        }
        if (out_share_hash_rpc) {
            std::string rev;
            rev.reserve(64);
            for (int i = 31; i >= 0; --i) {
                char buf[3];
                snprintf(buf, sizeof(buf), "%02x", header_hash[static_cast<size_t>(i)]);
                rev.append(buf);
            }
            *out_share_hash_rpc = std::move(rev);
        }

        std::string stats_str;
        if (vardiff && vardiff_state) {
            double rate_h_s = vardiff->getEstimatedHashrate(*vardiff_state);
            double conf_margin = vardiff->getConfidenceMarginPct(*vardiff_state);
            double luck = vardiff->getBatchLuckPct(*vardiff_state);
            double health = vardiff->getStabilityScore(*vardiff_state);

            std::ostringstream ss;
            ss << " rate=" << stratum_local::format_hashrate(rate_h_s)
               << " (±" << std::fixed << std::setprecision(0) << conf_margin << "% conf)"
               << " luck=" << std::fixed << std::setprecision(0) << luck << "%"
               << " health=" << std::fixed << std::setprecision(0) << health << "%";
            stats_str = ss.str();
        }

        g_total_shares_accepted.fetch_add(1, std::memory_order_relaxed);

        if (meets_network) {
            auto now = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lock(sub_mutex);
                pending_submissions.push_back({
                    job.job_id,
                    job.height,
                    share.getVersion(),
                    share.getNtime(),
                    share.getNonce(),
                    extended_cb,
                    nullptr,
                    0,
                    now,
                    now
                });
            }
            SL_LOG_INFO("[SHARE ACCEPTED] #" << share.getShareId()
                        << " worker=" << user_identity
                        << " job=" << job_id
                        << " nonce=0x" << std::hex << share.getNonce() << std::dec
                        << " diff=" << stratum_local::format_difficulty(target_diff)
                        << " share_diff=" << stratum_local::format_difficulty(share_diff)
                        << stats_str
                        << " [MEETS NETWORK TARGET: QUEUED FOR RELAY]");
            return {stratum::capnp::ShareStatus::ACCEPTED, "block-accepted", true, new_target_opt};
        }

        SL_LOG_DEBUG("[SHARE ACCEPTED] #" << share.getShareId()
                     << " worker=" << user_identity
                     << " job=" << job_id
                     << " nonce=0x" << std::hex << share.getNonce() << std::dec
                     << " diff=" << stratum_local::format_difficulty(target_diff)
                     << " share_diff=" << stratum_local::format_difficulty(share_diff)
                     << stats_str);

        return {stratum::capnp::ShareStatus::ACCEPTED, "valid-share", false, new_target_opt};
    };

    httpServer.setShareCallback([&](const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<stratum_local::WsClientSession> session) -> stratum_local::WsShareResult {
        if (!session) {
            SL_LOG_WARN("[SHARE REJECT] #" << share.getShareId() << " invalid session");
            return {stratum::capnp::ShareStatus::OTHER_ERROR, "invalid-session", false, std::nullopt, 1.0, ""};
        }
        double s_diff = 1.0;
        std::string s_hash;
        auto res = process_share(share, session->session_id, session->user_identity, session->script_sig_body, session->target, nullptr, &s_diff, &s_hash);
        return {res.status, res.reason, res.block_found, res.new_target, s_diff, s_hash};
    });

    stratum_local::TlsCredentials creds;
    if (config.enable_tls) {
        std::string tls_err;
        if (!stratum_local::setup_tls_credentials(config, creds, tls_err)) {
            SL_LOG_ERROR("[TLS ERROR] " << tls_err);
            return 1;
        }

        if (creds.is_self_signed) {
            SL_LOG_INFO("[TLS] Generated ephemeral self-signed RSA-2048 certificate ("
                        << creds.fingerprint_sha256 << ")");
        } else {
            SL_LOG_INFO("[TLS] Loaded certificate from " << config.tls_cert_path
                        << " (" << creds.fingerprint_sha256 << ")");
        }
    }

    uint32_t num_workers = config.workers;
    if (num_workers == 0) {
        num_workers = std::max(1u, std::thread::hardware_concurrency());
    }

    std::vector<std::promise<bool>> startup_promises(num_workers);
    std::vector<std::future<bool>> startup_futures;
    startup_futures.reserve(num_workers);
    for (auto& p : startup_promises) {
        startup_futures.push_back(p.get_future());
    }

    workers.reserve(num_workers);
    for (uint32_t i = 0; i < num_workers; ++i) {
        auto worker = std::make_unique<WorkerReactor>();
        worker->id = i;
        worker->server = std::make_shared<stratum_local::StratumTcpServer>(config.tcp_port);
        worker->server->setNetworkMagic(stratum_local::get_network_magic(config.chain));
        worker->server->setVardiffEngine(shared_vardiff);

        worker->server->setShareCallback([&](const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<stratum_local::ClientSession> session) -> stratum_local::StratumTcpServer::ShareResult {
            if (!session) {
                SL_LOG_WARN("[SHARE REJECT] #" << share.getShareId() << " invalid session");
                return {stratum::capnp::ShareStatus::OTHER_ERROR, "invalid-session", false};
            }
            return process_share(share, session->session_id, session->user_identity, session->script_sig_body, session->target, &session->vardiff_state);
        });

        worker->thread = std::thread([&, w_ptr = worker.get(), idx = i]() {
            try {
                auto ioCtx = kj::setupAsyncIo();
                auto& w_waitScope = ioCtx.waitScope;
                auto& w_timer = ioCtx.provider->getTimer();

                w_ptr->executor = kj::getCurrentThreadExecutor().addRef();

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
                struct WorkerErrorHandler final : public kj::TaskSet::ErrorHandler {
                    uint32_t worker_idx;
                    WorkerErrorHandler(uint32_t idx) : worker_idx(idx) {}
                    void taskFailed(kj::Exception&& exception) override {
                        SL_LOG_DEBUG("[WORKER " << worker_idx << " TASK EXCEPTION] " << exception.getDescription().cStr());
                    }
                };
#pragma GCC diagnostic pop

                WorkerErrorHandler errorHandler(idx);
                kj::TaskSet tasks(errorHandler);

                // 1. Create SO_REUSEPORT cleartext TCP listener
                auto listener = stratum_local::create_reuseport_listener(
                    *ioCtx.lowLevelProvider, config.bind_address, config.tcp_port
                );

                struct AcceptLoop {
                    kj::ConnectionReceiver& listener;
                    stratum_local::StratumTcpServer& server;
                    kj::TaskSet& tasks;
                    kj::Promise<void> loop() {
                        return listener.accept().then([this](kj::Own<kj::AsyncIoStream> stream) mutable {
                            tasks.add(server.acceptSession(kj::mv(stream)));
                            return loop();
                        });
                    }
                };

                auto acceptLoop = kj::heap<AcceptLoop>(AcceptLoop{*listener, *w_ptr->server, tasks});
                auto acceptPromise = acceptLoop->loop().eagerlyEvaluate([idx](kj::Exception&& e) {
                    SL_LOG_ERROR("[WORKER " << idx << " TCP ACCEPT ERROR] " << e.getDescription().cStr());
                }).attach(kj::mv(acceptLoop));

                // 2. If TLS enabled, create SO_REUSEPORT TLS listener
                std::unique_ptr<stratum_local::StratumTlsServerContext> tlsCtx;
                kj::Own<kj::ConnectionReceiver> tlsReceiver;
                kj::Promise<void> tlsAcceptPromise = kj::READY_NOW;
                if (config.enable_tls) {
                    tlsCtx = std::make_unique<stratum_local::StratumTlsServerContext>(creds);
                    auto rawTlsListener = stratum_local::create_reuseport_listener(
                        *ioCtx.lowLevelProvider, config.bind_address, config.tls_port
                    );
                    tlsReceiver = tlsCtx->wrapPort(kj::mv(rawTlsListener));

                    auto tlsAcceptLoop = kj::heap<AcceptLoop>(AcceptLoop{*tlsReceiver, *w_ptr->server, tasks});
                    tlsAcceptPromise = tlsAcceptLoop->loop().eagerlyEvaluate([idx](kj::Exception&& e) {
                        SL_LOG_ERROR("[WORKER " << idx << " TLS ACCEPT ERROR] " << e.getDescription().cStr());
                    }).attach(kj::mv(tlsAcceptLoop));
                }

                startup_promises[idx].set_value(true);

                while (g_running.load(std::memory_order_relaxed)) {
                    w_ptr->server->processPendingBroadcasts();
                    w_timer.afterDelay(10 * kj::MILLISECONDS).wait(w_waitScope);
                }

                // Cleanly cancel accept loops and background session tasks
                acceptPromise = kj::READY_NOW;
                tlsAcceptPromise = kj::READY_NOW;
                tasks.clear();
                listener = nullptr;
                tlsReceiver = nullptr;
                tlsCtx.reset();

                // Drop executor reference and drain remaining events
                w_ptr->executor = nullptr;
                w_waitScope.poll();
            } catch (const std::exception& e) {
                SL_LOG_ERROR("[WORKER " << idx << " FATAL] " << e.what());
                try { startup_promises[idx].set_value(false); } catch (...) {}
            } catch (const kj::Exception& e) {
                SL_LOG_ERROR("[WORKER " << idx << " KJ FATAL] " << e.getDescription().cStr());
                try { startup_promises[idx].set_value(false); } catch (...) {}
            }
        });

        workers.push_back(std::move(worker));
    }

    bool all_ok = true;
    for (size_t i = 0; i < startup_futures.size(); ++i) {
        if (!startup_futures[i].get()) {
            all_ok = false;
        }
    }
    if (!all_ok) {
        SL_LOG_ERROR("[SERVER ERROR] One or more worker reactor threads failed to start.");
        g_running.store(false);
        for (auto& w : workers) {
            if (w->thread.joinable()) w->thread.join();
        }
        return 1;
    }

    SL_LOG_INFO("[NET] Direct Framed TCP server listening on "
                << config.bind_address << ":" << config.tcp_port << " ("
                << num_workers << (num_workers == 1 ? " worker reactor thread" : " SO_REUSEPORT worker reactor threads")
                << "). Ready for miners.");

    if (config.enable_tls) {
        SL_LOG_INFO("[NET] Direct Framed TCP+TLS server listening on "
                    << config.bind_address << ":" << config.tls_port << " (stratum+tcps://, "
                    << num_workers << (num_workers == 1 ? " worker reactor thread" : " SO_REUSEPORT worker reactor threads")
                    << "). Ready for secure miners.");
    }

    std::unique_ptr<kj::HttpServer> kjHttpServer;
    kj::Own<kj::ConnectionReceiver> httpReceiver;
    kj::Promise<void> httpListenPromise = kj::READY_NOW;
    if (config.http_port > 0) {
        auto httpAddr = network.parseAddress(config.bind_address.c_str(), config.http_port).wait(waitScope);
        httpReceiver = httpAddr->listen();
        kjHttpServer = std::make_unique<kj::HttpServer>(timer, httpServer.getHeaderTable(), httpServer);
        httpListenPromise = kjHttpServer->listenHttp(*httpReceiver).eagerlyEvaluate([](kj::Exception&& e) {
            SL_LOG_ERROR("[HTTP ACCEPT ERROR] " << e.getDescription().cStr());
        });

        SL_LOG_INFO("[NET] Companion HTTP/WS server listening on "
                    << config.bind_address << ":" << config.http_port << " (http://, ws://). Ready for web clients.");
    }

    // 1. Dedicated Consensus Pre-Validation IPC Thread (validationClient)
    // Runs an isolated Cap'n Proto connection and event loop that NEVER calls waitNext(),
    // guaranteeing immediate 1-3ms checkBlock responses.
    std::thread valThread([&]() {
        stratum_local::MiningClient validationClient(config.socket_path);

        while (g_running.load() && !validationClient.isConnected()) {
            if (validationClient.connect()) {
                SL_LOG_INFO("[IPC] Consensus validation client connected to Bitcoin Core!");
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        while (g_running.load()) {
            std::vector<ValidationTask> tasks;
            {
                std::unique_lock<std::mutex> lock(val_task_mutex);
                val_cv.wait_for(lock, std::chrono::milliseconds(100), [&]() {
                    return !pending_validations.empty() || !g_running.load();
                });
                if (!g_running.load()) break;
                if (pending_validations.empty()) continue;
                tasks = std::move(pending_validations);
                pending_validations.clear();
            }

            if (!validationClient.isConnected()) {
                if (!validationClient.connect()) {
                    {
                        std::lock_guard<std::mutex> lock(val_mutex);
                        for (auto& task : tasks) {
                            in_flight_keys.erase(task.val_key_hex);
                            val_cache.put(task.val_key_hex, {true, "validation-client-disconnected", stratum_local::ScriptValidationStatus::PROVISIONALLY_VALID});
                            SL_LOG_WARN("[CONSENSUS] Node checkBlock returned inconclusive (validation-client-disconnected); accepted share provisionally on local structural checks.");
                        }
                    }
                    for (auto& task : tasks) {
                        if (task.promise) {
                            task.promise->set_value({false, "validation-client-disconnected", ""});
                        }
                    }
                    continue;
                }
            }

            for (auto& task : tasks) {
                auto res = validationClient.checkBlock(task.block, /*check_pow=*/false);
                {
                    std::lock_guard<std::mutex> lock(val_mutex);
                    in_flight_keys.erase(task.val_key_hex);
                    if (res.valid) {
                        val_cache.put(task.val_key_hex, {true, res.reason, stratum_local::ScriptValidationStatus::VALID});
                    } else if (stratum_local::is_inconclusive_error(res.reason)) {
                        val_cache.put(task.val_key_hex, {true, res.reason, stratum_local::ScriptValidationStatus::PROVISIONALLY_VALID});
                        SL_LOG_WARN("[CONSENSUS] Node checkBlock returned inconclusive ("
                                    << res.reason << "); accepted share provisionally on local structural checks.");
                    } else {
                        val_cache.put(task.val_key_hex, {false, res.reason, stratum_local::ScriptValidationStatus::INVALID});
                        SL_LOG_WARN("[PRE-VALIDATION REJECT] " << res.reason << " (" << res.debug << ")");
                    }
                }
                if (task.promise) {
                    task.promise->set_value(res);
                }
            }
        }
        validationClient.disconnect();
    });

    // 2. Dedicated Template Streamer & Winning Solution Relay IPC Thread (templateClient)
    std::thread templateThread([&]() {
        stratum_local::MiningClient templateClient(config.socket_path);
        uint32_t last_height = 0;
        std::array<uint8_t, 32> last_prev_hash{};
        auto last_watchdog = std::chrono::steady_clock::now();

        auto apply_server_policy = [&](stratum_local::MiningJobData& job) {
            if (!config.graffiti.empty()) {
                job.script_sig_head.insert(
                    job.script_sig_head.end(),
                    config.graffiti.begin(),
                    config.graffiti.end()
                );
            }
            if (!config.payouts.empty()) {
                stratum_local::ServerPayoutPlan plan;
                std::string err;
                uint64_t total_sats = job.total_reward_sats > 0
                    ? job.total_reward_sats
                    : static_cast<uint64_t>(job.block_reward_remaining > 0 ? job.block_reward_remaining : 0);
                if (stratum_local::calculate_server_payouts(total_sats, config.payouts, plan, err)) {
                    for (const auto& txout : plan.server_txouts) {
                        job.required_outputs.push_back(txout);
                    }
                    job.block_reward_remaining = static_cast<int64_t>(plan.miner_remaining_sats);
                } else {
                    SL_LOG_ERROR("[PAYOUT ERROR] " << err);
                }
            }
        };

        auto broadcast_job = [&](const std::vector<uint8_t>& job_bytes) {
            for (auto& worker : workers) {
                worker->server->queueBroadcast(job_bytes);
                if (worker->executor && worker->executor->isLive()) {
                    try {
                        worker->executor->executeAsync([s = worker->server.get()]() {
                            s->processPendingBroadcasts();
                        }).detach([](kj::Exception&&) {});
                    } catch (...) {}
                }
            }
            if (config.http_port > 0) {
                httpServer.queueBroadcast(job_bytes);
            }
            if (mcast.isEnabled()) {
                mcast.broadcastJob(job_bytes);
            }
        };

        std::deque<SubmissionTask> active_solution_queue;

        auto prune_and_sync_jobs = [&](uint64_t latest_id, const std::array<uint8_t, 32>& cur_prev_hash) {
            auto now_prune = std::chrono::steady_clock::now();
            auto expiry_dur = std::chrono::seconds(config.template_expiry_seconds);

            for (auto it = active_jobs.begin(); it != active_jobs.end();) {
                bool is_old_tip = (it->second.prev_hash != cur_prev_hash);
                bool is_expired = (now_prune - it->second.created_at > expiry_dur);
                bool is_latest  = (it->first == latest_id);

                if (is_old_tip || (is_expired && !is_latest)) {
                    it = active_jobs.erase(it);
                } else {
                    ++it;
                }
            }

            std::unordered_set<uint64_t> keep_ids;
            for (const auto& [jid, _] : active_jobs) {
                keep_ids.insert(jid);
            }
            for (const auto& s : active_solution_queue) {
                keep_ids.insert(s.job_id);
            }
            templateClient.retainTemplates(keep_ids);
        };

        while (g_running.load()) {
            // Ingest any pending winning block submissions into active solution queue
            {
                std::lock_guard<std::mutex> lock(sub_mutex);
                if (!pending_submissions.empty()) {
                    for (auto& s : pending_submissions) {
                        active_solution_queue.push_back(std::move(s));
                    }
                    pending_submissions.clear();
                }
            }

            if (!templateClient.isConnected()) {
                if (templateClient.connect()) {
                    SL_LOG_INFO("[IPC] Connected to Bitcoin Core!");
                    auto job_opt = templateClient.createNewBlock();
                    if (job_opt) {
                        apply_server_policy(*job_opt);

                        // If server payouts are configured, verify candidate coinbase with Bitcoin Core checkBlock!
                        if (!config.payouts.empty()) {
                            std::vector<std::vector<uint8_t>> dummy_payouts;
                            if (job_opt->block_reward_remaining > 0) {
                                uint64_t miner_sats = static_cast<uint64_t>(job_opt->block_reward_remaining);
                                std::vector<uint8_t> dummy_out;
                                for (int b = 0; b < 8; ++b) dummy_out.push_back(static_cast<uint8_t>((miner_sats >> (8 * b)) & 0xff));
                                dummy_out.push_back(22); // CompactSize len
                                dummy_out.push_back(0x00); dummy_out.push_back(0x14); // P2WPKH
                                dummy_out.insert(dummy_out.end(), 20, 0x11); // dummy 20-byte hash
                                dummy_payouts.push_back(std::move(dummy_out));
                            }

                            uint8_t dummy_b = 0x00;
                            std::array<uint8_t, 4> dummy_t = {0x00, 0x00, 0x00, 0x00};

                            auto ext_cb = stratum_local::assemble_extended_coinbase(
                                job_opt->script_sig_head,
                                std::span<const uint8_t>(&dummy_b, 1),
                                dummy_t,
                                dummy_payouts,
                                job_opt->required_outputs,
                                job_opt->witness_reserved,
                                job_opt->coinbase_sequence,
                                job_opt->coinbase_lock_time
                            );
                            auto leg_cb = stratum_local::assemble_legacy_coinbase(
                                job_opt->script_sig_head,
                                std::span<const uint8_t>(&dummy_b, 1),
                                dummy_t,
                                dummy_payouts,
                                job_opt->required_outputs,
                                job_opt->coinbase_sequence,
                                job_opt->coinbase_lock_time
                            );
                            auto cb_txid = stratum_local::sha256d(leg_cb);
                            auto merkle_root = stratum_local::fold_merkle_root(cb_txid, job_opt->merkle_path);
                            auto header = stratum_local::assemble_block_header(
                                job_opt->version,
                                job_opt->prev_hash,
                                merkle_root,
                                job_opt->ntime,
                                job_opt->nbits,
                                0
                            );
                            auto test_block = stratum_local::assemble_raw_block(
                                header,
                                job_opt->total_tx_count,
                                ext_cb,
                                job_opt->raw_template_block,
                                job_opt->vtx1_offset
                            );

                            auto res = templateClient.checkBlock(test_block, /*check_pow=*/false);
                            if (!res.valid) {
                                if (stratum_local::is_inconclusive_error(res.reason)) {
                                    SL_LOG_WARN("[CONSENSUS] Server payouts checkBlock returned inconclusive ("
                                                << res.reason << "); proceeding with local structural checks.");
                                } else {
                                    SL_LOG_ERROR("[FATAL] Configured server payouts REJECTED by Bitcoin Core consensus: "
                                                 << res.reason << " (" << res.debug << ")");
                                    g_running.store(false);
                                    return;
                                }
                            } else {
                                SL_LOG_INFO("[IPC] Verified server payouts ACCEPTED by Bitcoin Core consensus!");
                            }
                        }

                        last_height = job_opt->height;
                        g_last_tip_height.store(job_opt->height, std::memory_order_relaxed);
                        last_prev_hash = job_opt->prev_hash;
                        last_watchdog = std::chrono::steady_clock::now();
                        {
                            std::lock_guard<std::mutex> lock(jobs_mutex);
                            active_tip_prev_hash = job_opt->prev_hash;
                            active_jobs[job_opt->job_id] = *job_opt;
                            prune_and_sync_jobs(job_opt->job_id, job_opt->prev_hash);
                        }
                        auto job_bytes = serialize_job(*job_opt);
                        SL_LOG_INFO("[IPC] Initial block template: height=" << job_opt->height
                                    << " reward=" << job_opt->block_reward_remaining << " sats ("
                                    << job_bytes.size() << " bytes)");
                        auto init_target = stratum_local::target_from_nbits(job_opt->nbits);
                        for (auto& worker : workers) {
                            worker->server->setNetworkTarget(init_target);
                        }
                        broadcast_job(job_bytes);
                    } else {
                        std::this_thread::sleep_for(std::chrono::milliseconds(200));
                        continue;
                    }
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    continue;
                }
            }

            // Process active solution queue with retry and backoff
            auto now_sol = std::chrono::steady_clock::now();
            for (auto it = active_solution_queue.begin(); it != active_solution_queue.end();) {
                // Expire if chain tip advanced >= 2 blocks past this block height
                if (last_height > 0 && it->height > 0 && last_height >= it->height + 2) {
                    SL_LOG_WARN("[SOLUTION QUEUE] Expiring stale solution at height "
                                << it->height << " (current tip=" << last_height << ")");
                    if (it->promise) it->promise->set_value(false);
                    it = active_solution_queue.erase(it);
                    continue;
                }

                // Expire if 15 seconds elapsed since first attempt
                if (now_sol - it->first_attempt >= std::chrono::seconds(15)) {
                    SL_LOG_WARN("[SOLUTION QUEUE] Solution submission timed out after 15s ("
                                << it->attempts << " attempts) at height " << it->height);
                    if (it->promise) it->promise->set_value(false);
                    it = active_solution_queue.erase(it);
                    continue;
                }

                // Check if ready for next retry
                if (now_sol < it->next_attempt) {
                    ++it;
                    continue;
                }

                it->attempts++;
                bool res = false;
                try {
                    res = templateClient.submitSolution(it->job_id, it->version, it->timestamp, it->nonce, it->coinbase);
                } catch (const std::exception&) {
                    res = false;
                }

                if (res) {
                    SL_LOG_INFO("🏆 [WINNING BLOCK] Solution accepted by Bitcoin Core and relayed to P2P network!");
                    if (it->promise) it->promise->set_value(true);
                    it = active_solution_queue.erase(it);
                } else {
                    SL_LOG_WARN("[SOLUTION QUEUE] Upstream submitSolution inconclusive/pending. Retrying (attempt "
                                << it->attempts << ")...");
                    it->next_attempt = now_sol + std::chrono::milliseconds(150 * it->attempts);
                    ++it;
                }
            }

            // Stream new templates as blockchain tip advances or fees increase by >= 50k sats
            // With active pending solutions, waitNext timeout is shortened to 50ms (0.05s) to drive 150ms retry ticks
            double wait_timeout = active_solution_queue.empty() ? 0.2 : 0.05;
            auto next_job = templateClient.waitNext(wait_timeout, 50000);
            if (next_job) {
                apply_server_policy(*next_job);
                bool is_new_tip = (next_job->height != last_height || next_job->prev_hash != last_prev_hash);
                last_height = next_job->height;
                g_last_tip_height.store(next_job->height, std::memory_order_relaxed);
                last_prev_hash = next_job->prev_hash;
                last_watchdog = std::chrono::steady_clock::now();

                {
                    std::lock_guard<std::mutex> lock(jobs_mutex);
                    active_tip_prev_hash = next_job->prev_hash;
                    active_jobs[next_job->job_id] = *next_job;
                    prune_and_sync_jobs(next_job->job_id, next_job->prev_hash);
                }
                auto job_bytes = serialize_job(*next_job);
                SL_LOG_INFO("[IPC] Template update received: height=" << next_job->height
                            << " job_id=" << next_job->job_id
                            << " reward=" << next_job->block_reward_remaining << " sats"
                            << (is_new_tip ? " (NEW BLOCK TIP)" : " (FEE INCREASE >= 50k sats)"));
                auto tip_target = stratum_local::target_from_nbits(next_job->nbits);
                for (auto& worker : workers) {
                    worker->server->setNetworkTarget(tip_target);
                }
                broadcast_job(job_bytes);
            } else if (templateClient.isConnected()) {
                // If 25s elapsed without tip change or fee increase >= 50k sats:
                // Pull a fresh block template to refresh timestamp and mempool, and broadcast.
                // This keeps miner pipelines active and resets the 60s miner watchdog!
                auto now = std::chrono::steady_clock::now();
                if (now - last_watchdog >= std::chrono::seconds(25)) {
                    last_watchdog = now;
                    auto fresh_job = templateClient.createNewBlock();
                    if (fresh_job) {
                        apply_server_policy(*fresh_job);
                        {
                            std::lock_guard<std::mutex> lock(jobs_mutex);
                            active_jobs[fresh_job->job_id] = *fresh_job;
                            prune_and_sync_jobs(fresh_job->job_id, fresh_job->prev_hash);
                        }
                        auto job_bytes = serialize_job(*fresh_job);
                        broadcast_job(job_bytes);
                        SL_LOG_DEBUG("[IPC] Periodic watchdog refresh broadcasted: height=" << fresh_job->height
                                     << " job_id=" << fresh_job->job_id
                                     << " reward=" << fresh_job->block_reward_remaining << " sats");
                    }
                }
            }
        }
        templateClient.interruptWait();
        templateClient.disconnect();
    });

    auto last_mining_ticker = std::chrono::steady_clock::now();
    uint64_t last_shares_accepted_count = 0;
    uint64_t last_shares_rejected_count = 0;

    while (g_running.load()) {
        if (config.http_port > 0) {
            httpServer.processPendingBroadcasts();
        }

        auto now_tick = std::chrono::steady_clock::now();
        if (now_tick - last_mining_ticker >= std::chrono::seconds(60)) {
            double elapsed_s = std::chrono::duration<double>(now_tick - last_mining_ticker).count();
            last_mining_ticker = now_tick;

            size_t total_active_workers = 0;
            double total_hashrate = 0.0;
            for (const auto& worker : workers) {
                auto w_stats = worker->server->getMiningStats();
                total_active_workers += w_stats.active_workers;
                total_hashrate += w_stats.estimated_hashrate_h_s;
            }

            if (total_active_workers > 0) {
                uint64_t cur_acc = g_total_shares_accepted.load(std::memory_order_relaxed);
                uint64_t cur_rej = g_total_shares_rejected.load(std::memory_order_relaxed);
                uint64_t acc_delta = (cur_acc >= last_shares_accepted_count) ? (cur_acc - last_shares_accepted_count) : 0;
                uint64_t rej_delta = (cur_rej >= last_shares_rejected_count) ? (cur_rej - last_shares_rejected_count) : 0;
                last_shares_accepted_count = cur_acc;
                last_shares_rejected_count = cur_rej;

                double shares_per_sec = static_cast<double>(acc_delta) / (elapsed_s > 0 ? elapsed_s : 1.0);
                uint64_t total_delta = acc_delta + rej_delta;
                double rej_pct = (total_delta > 0) ? (static_cast<double>(rej_delta) * 100.0 / static_cast<double>(total_delta)) : 0.0;

                SL_LOG_INFO("[MINING] " << total_active_workers << (total_active_workers == 1 ? " miner online | " : " miners online | ")
                            << stratum_local::format_hashrate(total_hashrate) << " | "
                            << std::fixed << std::setprecision(1) << shares_per_sec << " shares/s ("
                            << std::setprecision(2) << rej_pct << "% rejects) | tip=" << g_last_tip_height.load(std::memory_order_relaxed));
            }
        }

        // Drive the event loop via epoll_wait: wakes up immediately in microseconds
        // when any socket I/O arrives, or after at most 10ms if completely idle.
        timer.afterDelay(10 * kj::MILLISECONDS).wait(waitScope);
    }

    SL_LOG_INFO("\nStopping stratum-locald...");
    g_running.store(false);

    // Stop background IPC worker threads first so no new jobs or validations are dispatched
    val_cv.notify_all();
    if (valThread.joinable()) {
        valThread.join();
    }
    if (templateThread.joinable()) {
        templateThread.join();
    }

    // Wake up workers to break out of their 10ms wait immediately
    for (auto& worker : workers) {
        if (worker->executor && worker->executor->isLive()) {
            try {
                worker->executor->executeAsync([]() {}).detach([](kj::Exception&&) {});
            } catch (...) {}
        }
    }
    for (auto& worker : workers) {
        if (worker->thread.joinable()) {
            worker->thread.join();
        }
    }

    // Cleanly cancel HTTP server listener and drain main thread event loop
    httpListenPromise = kj::READY_NOW;
    kjHttpServer.reset();
    httpReceiver = nullptr;
    waitScope.poll();

    return 0;
}
