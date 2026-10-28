#include "stratum-local/tcp_server.h"
#include "stratum-local/validator.h"
#include "stratum-local/job.h"
#include "stratum-local/multicast.h"
#include "stratum-local/mining_client.h"
#include "stratum-local/common.h"
#include "stratum-local/config.h"
#include "stratum-local/framing.h"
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
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace {

std::atomic<bool> g_running{true};
std::atomic<uint32_t> g_last_tip_height{0};

void handle_signal(int) {
    g_running.store(false);
}

struct ValidationTask {
    std::string val_key_hex;
    uint32_t job_id{0};
    std::array<uint8_t, 80> header{};
    std::vector<uint8_t> extended_cb;
    std::shared_ptr<std::promise<stratum_local::CheckBlockResult>> promise{nullptr};
};

struct SubmissionTask {
    uint32_t job_id{0};
    uint32_t height{0};
    uint32_t version{0};
    uint32_t timestamp{0};
    uint32_t nonce{0};
    std::vector<uint8_t> coinbase;
    std::shared_ptr<std::promise<bool>> promise;
    uint32_t attempts{0};
    std::string last_reason;
    std::string last_debug;
    std::chrono::steady_clock::time_point first_attempt{};
    std::chrono::steady_clock::time_point next_attempt{};
};

std::vector<uint8_t> serialize_job(const stratum_local::MiningJobData& job) {
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto mjob = root.initMiningJob();

    // --- 1. Job Control & Dispatch ---
    mjob.setJobId(job.job_id);
    mjob.setVersionRollingMask(job.version_rolling_mask);

    // --- 2. Candidate Coinbase Assembly Envelope (Leaf 0) ---
    mjob.setCoinbaseVersion(job.coinbase_version);
    mjob.setCoinbaseSequence(job.coinbase_sequence);
    mjob.setCoinbaseLockTime(job.coinbase_lock_time);

    mjob.setScriptSigHead(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.script_sig_head.data()), job.script_sig_head.size()));
    if (!job.script_sig_tail.empty()) {
        mjob.setScriptSigTail(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.script_sig_tail.data()), job.script_sig_tail.size()));
    } else {
        mjob.setScriptSigTail(kj::arrayPtr(static_cast<const capnp::byte*>(nullptr), 0));
    }
    if (!job.template_graffiti.empty()) {
        mjob.setTemplateGraffiti(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.template_graffiti.data()), job.template_graffiti.size()));
    } else {
        mjob.setTemplateGraffiti(kj::arrayPtr(static_cast<const capnp::byte*>(nullptr), 0));
    }

    mjob.setTemplateVouts(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.template_vouts.data()), job.template_vouts.size()));

    // --- 3. Merkle Root Construction ---
    if (!job.merkle_path.empty()) {
        mjob.setMerklePath(kj::arrayPtr(
            reinterpret_cast<const capnp::byte*>(job.merkle_path.data()),
            job.merkle_path.size() * sizeof(std::array<uint8_t, 32>)));
    } else {
        mjob.setMerklePath(kj::arrayPtr(static_cast<const capnp::byte*>(nullptr), 0));
    }

    // --- 4. Block Header Consensus Fields (80-Byte Block Header) ---
    mjob.setVersion(job.version);
    mjob.setPrevHash(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(job.prev_hash.data()), 32));
    mjob.setNtime(job.ntime);
    mjob.setNbits(job.nbits);

    // --- 5. Block Template Telemetry & Resource Budgets ---
    mjob.setHeight(job.height);
    mjob.setTotalSats(job.total_sats);
    mjob.setUnallocatedSats(job.unallocated_sats);
    mjob.setTxCount(job.tx_count);
    mjob.setCoinbaseWeightBudget(job.coinbase_weight_budget);
    mjob.setTemplateVoutCount(job.template_vout_count);
    mjob.setGraffitiBudget(job.graffiti_budget);
    mjob.setScriptSigLen(job.script_sig_len);

    auto flat = capnp::messageToFlatArray(msg);
    auto bytes = flat.asBytes();
    return std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(bytes.begin()), reinterpret_cast<const uint8_t*>(bytes.end()));
}

} // anonymous namespace

int main(int argc, char* argv[]) {
    stratum_local::ServerConfig config;
    std::string err_msg;
    if (!stratum_local::load_server_config(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        SL_LOG_ERROR("[CONFIG ERROR] " << err_msg);
        return 1;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::string sha_impl = stratum_local::init_crypto();

    if (config.log_level <= stratum_local::LogLevel::INFO) {
        std::cout << "==================================================" << std::endl;
        std::cout << " stratum-locald: Stratum Local Companion Daemon   " << std::endl;
        char magic_hex[16];
        snprintf(magic_hex, sizeof(magic_hex), "0x%08X", config.magic);
        std::cout << "  Network Magic             : " << magic_hex << std::endl;
        std::cout << "  Log Level                 : " << stratum_local::log_level_to_string(config.log_level) << std::endl;
        if (!config.server_identity.empty()) {
            std::cout << "  Server Identity           : " << config.server_identity << std::endl;
        }
        std::cout << "  Server Agent              : " << config.server_agent << std::endl;
        if (!config.config_file_path.empty()) {
            std::cout << "  Config File               : " << config.config_file_path << std::endl;
        }
        std::cout << "  Bind Address              : " << config.bind_address << std::endl;
        if (config.tcp_port > 0) {
            std::cout << "  TCP Port                  : " << config.tcp_port << std::endl;
        } else {
            std::cout << "  TCP Listener              : DISABLED" << std::endl;
        }
        if (!config.listen_socket.empty()) {
            std::cout << "  UNIX Domain Socket        : " << config.listen_socket << std::endl;
        }
        if (config.enable_multicast) {
            std::cout << "  UDP Multicast             : ENABLED (" << config.mcast_group << ":" << config.mcast_port << ", TTL=" << static_cast<int>(config.mcast_ttl) << ")" << std::endl;
        } else {
            std::cout << "  UDP Multicast             : DISABLED" << std::endl;
        }
        std::cout << "  Bitcoin Core IPC          : " << config.socket_path << std::endl;
        std::cout << "  Template Interval         : " << config.template_interval_s << "s (watchdog & wait timeout)" << std::endl;
        std::cout << "  Template Expiry Window    : " << config.template_expiry_seconds() << "s (3 intervals same-tip retention)" << std::endl;
        if (config.fee_threshold == std::numeric_limits<int64_t>::max()) {
            std::cout << "  Fee Threshold             : DISABLED (tip changes only)" << std::endl;
        } else {
            std::cout << "  Fee Threshold             : " << config.fee_threshold << " sats" << std::endl;
        }
        std::cout << "  Validation Cache Capacity : " << config.val_cache_size << " scripts (LRU)" << std::endl;
        std::cout << "  Unallocated Funds         : " << (config.allow_unallocated ? "ALLOWED (unallocated funds permitted)" : "DISALLOWED (shares leaving unallocated funds rejected)") << std::endl;
        std::cout << "  Non-standard Payout Scripts: " << (config.allow_non_standard_payouts ? "ALLOWED (non-standard scripts permitted)" : "DISALLOWED (standard scripts only)") << std::endl;
        std::cout << "  SHA-256 Acceleration      : " << sha_impl << std::endl;
        std::cout << "  Workers                   : " << config.workers << (config.workers == 1 ? " (single reactor)" : " (SO_REUSEPORT multi-reactor)") << std::endl;
        std::cout << "  Coinbase Reserved Weight  : " << config.block_reserved_weight << " WU" << std::endl;
        std::cout << "  Min Difficulty (PoW cutoff): " << stratum_local::format_difficulty(config.min_difficulty) << std::endl;
        std::cout << "  Target Share Interval     : " << config.target_share_interval_s << "s" << std::endl;
        std::cout << "  Retarget Interval         : " << config.retarget_interval_s << "s (cooldown & grace)" << std::endl;
        std::cout << "  Vardiff Trigger Interval  : " << config.vardiff_trigger_interval_s << "s" << std::endl;
        if (config.initial_difficulty.has_value()) {
            std::cout << "  Initial Difficulty        : " << stratum_local::format_difficulty(*config.initial_difficulty) << std::endl;
        }
        if (config.max_hashrate > 0) {
            std::cout << "  Worker Hashrate Cap       : " << stratum_local::format_hashrate(static_cast<double>(config.max_hashrate)) << std::endl;
        }
        if (config.max_difficulty < 1e15) {
            std::cout << "  Max Difficulty            : " << stratum_local::format_difficulty(config.max_difficulty) << std::endl;
        }
        std::cout << "  Inactivity Timeout        : " << config.inactivity_timeout_seconds << "s" << std::endl;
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
    auto& timer = ioContext.provider->getTimer();

    stratum_local::VardiffConfig vardiff_cfg;
    vardiff_cfg.target_share_interval_s = config.target_share_interval_s;
    vardiff_cfg.retarget_interval_s = config.retarget_interval_s;
    vardiff_cfg.vardiff_trigger_interval_s = config.vardiff_trigger_interval_s;
    vardiff_cfg.min_difficulty = config.min_difficulty;
    if (config.initial_difficulty.has_value()) {
        vardiff_cfg.initial_difficulty = *config.initial_difficulty;
    } else {
        vardiff_cfg.initial_difficulty = std::max(config.min_difficulty, 1.0);
    }
    vardiff_cfg.max_difficulty = config.max_difficulty;
    if (config.max_hashrate > 0 && config.max_difficulty >= 1e15) {
        double max_d = stratum_local::difficulty_for_hashrate(static_cast<double>(config.max_hashrate), vardiff_cfg.target_share_interval_s) * 1.5;
        vardiff_cfg.max_difficulty = std::max(vardiff_cfg.min_difficulty, max_d);
    }
    auto shared_vardiff = std::make_shared<stratum_local::VardiffEngine>(vardiff_cfg);

    auto shared_validator = std::make_shared<stratum_local::StratumValidator>();
    shared_validator->setEnabled(true);
    shared_validator->setAllowUnallocated(config.allow_unallocated);
    shared_validator->setAllowNonStandardPayouts(config.allow_non_standard_payouts);
    shared_validator->setMinDifficulty(config.min_difficulty);
    shared_validator->setMaxHashrate(config.max_hashrate);

    struct WorkerReactor {
        uint32_t id{0};
        std::shared_ptr<stratum_local::StratumServer> server;
        kj::Own<const kj::Executor> executor;
        std::thread thread;
    };
    std::vector<std::unique_ptr<WorkerReactor>> workers;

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
    std::atomic<const kj::Executor*> template_executor{nullptr};
    std::atomic<stratum_local::MiningClient*> g_template_client{nullptr};

    std::mutex val_mutex;
    stratum_local::LruCache<std::string, stratum_local::ScriptValidationEntry> val_cache(config.val_cache_size);
    std::unordered_set<std::string> in_flight_keys;

    // Node-specific consensus pre-validation cache & winning solution relay handler
    // (6-layer protocol share validation is performed by StratumServer::m_validator)
    auto handle_validated_share = [&](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession> session,
        const stratum_local::ValidatedShare& val
    ) -> stratum_local::StratumServer::ShareResult {
        const auto& user_identity = session->user_identity;
        const auto& job = val.job;

        // 1. Consensus Pre-Validation Caching (ScriptPubKey Invariant Caching)
        auto miner_vouts_capnp = share.getMinerVouts();
        std::span<const uint8_t> miner_vouts(reinterpret_cast<const uint8_t*>(miner_vouts_capnp.begin()), miner_vouts_capnp.size());
        auto val_key = stratum_local::compute_payout_script_key(miner_vouts);
        std::string val_key_hex = stratum_local::to_hex(val_key);

        {
            std::lock_guard<std::mutex> lock(val_mutex);
            stratum_local::ScriptValidationEntry cached_entry;
            if (val_cache.get(val_key_hex, cached_entry)) {
                if (!cached_entry.valid || cached_entry.status == stratum_local::ScriptValidationStatus::INVALID) {
                    stratum_local::StratumValidator::logShareReject(
                        share.getShareId(), user_identity, "consensus-invalid", cached_entry.reason);
                    return {stratum::capnp::ShareStatus::REJECTED, "consensus-invalid", false, std::nullopt};
                }
            } else if (in_flight_keys.find(val_key_hex) == in_flight_keys.end()) {
                constexpr size_t MAX_PENDING_VALIDATIONS = 64;
                std::lock_guard<std::mutex> lock_task(val_task_mutex);
                if (pending_validations.size() >= MAX_PENDING_VALIDATIONS) {
                    val_cache.put(val_key_hex, {true, "queue-saturated", stratum_local::ScriptValidationStatus::PROVISIONALLY_VALID});
                    SL_LOG_WARN("[CONSENSUS] Pre-validation queue saturated (" << pending_validations.size()
                                << " tasks); provisionally accepting share for worker=" << user_identity);
                } else {
                    in_flight_keys.insert(val_key_hex);
                    pending_validations.push_back({val_key_hex, job.job_id, val.header, val.extended_cb, nullptr});
                    val_cv.notify_one();
                }
            }
        }

        // 2. Evaluate Vardiff retarget for logging & response
        std::optional<std::array<uint8_t, 32>> new_target_opt;
        if (shared_vardiff) {
            double old_diff = session->vardiff_state.current_difficulty;
            new_target_opt = shared_vardiff->recordShare(session->vardiff_state, val.net_target, std::chrono::steady_clock::now(), val.target_diff);
            if (new_target_opt.has_value()) {
                session->target = *new_target_opt;
                SL_LOG_INFO("[VARDIFF] conn=" << session->session_id
                            << " worker=" << (user_identity.empty() ? "unknown" : user_identity)
                            << " retarget: diff " << stratum_local::format_difficulty(old_diff)
                            << " -> " << stratum_local::format_difficulty(session->vardiff_state.current_difficulty));
            }
        }

        double target_diff = shared_vardiff ? session->vardiff_state.current_difficulty : val.target_diff;
        std::string stats_str;
        if (shared_vardiff) {
            double rate_h_s = shared_vardiff->getEstimatedHashrate(session->vardiff_state);
            double conf_margin = shared_vardiff->getConfidenceMarginPct(session->vardiff_state);

            std::ostringstream ss;
            ss << " rate=" << stratum_local::format_hashrate(rate_h_s)
               << " (±" << std::fixed << std::setprecision(0) << conf_margin << "% conf)";
            stats_str = ss.str();
        }

        if (val.meets_network) {
            auto now = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lock(sub_mutex);
                pending_submissions.push_back({
                    job.job_id,
                    job.height,
                    share.getVersion(),
                    share.getNtime(),
                    share.getNonce(),
                    val.extended_cb,
                    nullptr,
                    0,
                    {},
                    {},
                    now,
                    now
                });
            }
            const auto* exec = template_executor.load();
            auto* client = g_template_client.load();
            if (exec && exec->isLive() && client) {
                try {
                    exec->executeAsync([client]() {
                        client->interruptWait();
                    }).detach([](kj::Exception&&) {});
                } catch (...) {}
            }
            SL_LOG_INFO("[SHARE ACCEPTED] #" << static_cast<unsigned int>(share.getShareId())
                        << " worker=" << user_identity
                        << " job=" << job.job_id
                        << " nonce=0x" << std::hex << share.getNonce() << std::dec
                        << " diff=" << stratum_local::format_difficulty(target_diff)
                        << " share_diff=" << stratum_local::format_difficulty(val.share_diff)
                        << stats_str
                        << " [MEETS NETWORK TARGET: QUEUED FOR RELAY]");
            return {stratum::capnp::ShareStatus::ACCEPTED, "", true, new_target_opt, val.target_diff};
        }

        SL_LOG_DEBUG("[SHARE ACCEPTED] #" << static_cast<unsigned int>(share.getShareId())
                     << " worker=" << user_identity
                     << " job=" << job.job_id
                     << " nonce=0x" << std::hex << share.getNonce() << std::dec
                     << " diff=" << stratum_local::format_difficulty(target_diff)
                     << " share_diff=" << stratum_local::format_difficulty(val.share_diff)
                     << stats_str);

        return {stratum::capnp::ShareStatus::ACCEPTED, "", false, new_target_opt, val.target_diff};
    };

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
        worker->server = std::make_shared<stratum_local::StratumServer>(config.tcp_port);
        init_stratum_server(*worker->server, {
            .server_identity = config.server_identity,
            .server_agent = config.server_agent,
            .magic = config.magic,
            .inactivity_timeout_seconds = config.inactivity_timeout_seconds,
            .vardiff = shared_vardiff,
            .validator = shared_validator,
            .max_hashrate = config.max_hashrate,
            .enable_mining_ticker = false,
        });

        worker->server->setValidatedShareCallback(handle_validated_share);

        worker->thread = std::thread([&, w_ptr = worker.get(), idx = i]() {
            try {
                auto ioCtx = kj::setupAsyncIo();
                auto& w_waitScope = ioCtx.waitScope;
                auto& w_timer = ioCtx.provider->getTimer();
                w_ptr->server->setTimer(&w_timer);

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

                // 1. Create SO_REUSEPORT cleartext TCP listener (if enabled)
                kj::Own<kj::ConnectionReceiver> listener;
                kj::Promise<void> acceptPromise = kj::NEVER_DONE;
                if (config.tcp_port > 0) {
                    listener = stratum_local::create_reuseport_listener(
                        *ioCtx.lowLevelProvider, config.bind_address, config.tcp_port
                    );

                    acceptPromise = stratum_local::runServerAcceptLoop(*listener, *w_ptr->server, &tasks)
                        .eagerlyEvaluate([idx](kj::Exception&& e) {
                            SL_LOG_ERROR("[WORKER " << idx << " TCP ACCEPT ERROR] " << e.getDescription().cStr());
                        });
                }

                // 2. Create UNIX domain socket listener (Worker 0 only)
                kj::Own<kj::ConnectionReceiver> unix_listener;
                kj::Promise<void> unixAcceptPromise = kj::NEVER_DONE;
                if (idx == 0 && !config.listen_socket.empty()) {
                    try {
                        std::filesystem::path sock_path(config.listen_socket);
                        if (sock_path.has_parent_path()) {
                            std::error_code ec;
                            std::filesystem::create_directories(sock_path.parent_path(), ec);
                        }
                        if (config.listen_socket.front() != '@') {
                            unlink(config.listen_socket.c_str());
                        }
                        auto ep = stratum_local::Endpoint::parse(config.listen_socket);
                        unix_listener = ep.listen(ioCtx).wait(w_waitScope);
                        if (config.listen_socket.front() != '@') {
                            chmod(config.listen_socket.c_str(), 0666);
                        }

                        unixAcceptPromise = stratum_local::runServerAcceptLoop(*unix_listener, *w_ptr->server, &tasks)
                            .eagerlyEvaluate([idx](kj::Exception&& e) {
                                SL_LOG_ERROR("[WORKER " << idx << " UNIX ACCEPT ERROR] " << e.getDescription().cStr());
                            });
                        SL_LOG_INFO("[NET] Local UNIX domain socket listener active at " << config.listen_socket);
                    } catch (const std::exception& e) {
                        SL_LOG_WARN("[NET] Failed to bind UNIX domain socket " << config.listen_socket << ": " << e.what());
                    } catch (const kj::Exception& e) {
                        SL_LOG_WARN("[NET] Failed to bind UNIX domain socket " << config.listen_socket << ": " << e.getDescription().cStr());
                    }
                }

                startup_promises[idx].set_value(true);

                while (g_running.load(std::memory_order_relaxed)) {
                    w_ptr->server->processPendingBroadcasts();
                    w_timer.afterDelay(10 * kj::MILLISECONDS).wait(w_waitScope);
                }

                // Cleanly cancel accept loops and background session tasks
                acceptPromise = kj::READY_NOW;
                unixAcceptPromise = kj::READY_NOW;
                tasks.clear();
                listener = nullptr;
                unix_listener = nullptr;
                if (idx == 0 && !config.listen_socket.empty() && config.listen_socket.front() != '@') {
                    unlink(config.listen_socket.c_str());
                }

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


    // 1. Dedicated Consensus Pre-Validation IPC Thread (validationClient)
    // Runs an isolated Cap'n Proto connection and event loop that NEVER calls waitNext(),
    // guaranteeing immediate 1-3ms checkBlock responses.
    std::thread valThread([&]() {
        stratum_local::MiningClient validationClient(config.socket_path);
        validationClient.setBlockReservedWeight(config.block_reserved_weight);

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
                std::vector<uint8_t> candidate_raw_block;
                bool job_active = false;
                if (auto job_opt = shared_validator->getJob(task.job_id)) {
                    job_active = true;
                    candidate_raw_block = stratum_local::assemble_raw_block(
                        task.header,
                        job_opt->total_tx_count,
                        task.extended_cb,
                        job_opt->raw_template_block,
                        job_opt->vtx1_offset
                    );
                }

                if (!job_active) {
                    std::lock_guard<std::mutex> lock(val_mutex);
                    in_flight_keys.erase(task.val_key_hex);
                    val_cache.put(task.val_key_hex, {true, "job-expired", stratum_local::ScriptValidationStatus::PROVISIONALLY_VALID});
                    if (task.promise) {
                        task.promise->set_value({true, "job-expired", ""});
                    }
                    continue;
                }

                auto res = validationClient.checkBlock(candidate_raw_block, /*check_pow=*/false);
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
        g_template_client.store(&templateClient);
        templateClient.setBlockReservedWeight(config.block_reserved_weight);
        kj::Own<const kj::Executor> my_t_exec;
        uint32_t last_height = 0;
        std::array<uint8_t, 32> last_prev_hash{};
        auto last_watchdog = std::chrono::steady_clock::now();

        auto apply_server_policy = [&](stratum_local::MiningJobData& job) {
            stratum_local::apply_server_policy(config, job);
        };

        auto broadcast_job = [&](const std::vector<uint8_t>& job_bytes) {
            if (job_bytes.size() > stratum_local::MAX_FRAME_SIZE) {
                SL_LOG_ERROR("[BROADCAST ERROR] Refusing to broadcast MiningJob: payload exceeds 16 KiB ceiling (" << job_bytes.size() << " bytes)");
                return;
            }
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
            if (mcast.isEnabled()) {
                mcast.broadcastJob(job_bytes);
            }
        };

        std::deque<SubmissionTask> active_solution_queue;

        auto handle_new_template = [&](stratum_local::MiningJobData& job, const std::string& update_reason, bool policy_already_applied = false) {
            if (!policy_already_applied) {
                apply_server_policy(job);
            }
            bool is_new_tip = (job.height != last_height || job.prev_hash != last_prev_hash);
            last_height = job.height;
            g_last_tip_height.store(job.height, std::memory_order_relaxed);
            last_prev_hash = job.prev_hash;
            last_watchdog = std::chrono::steady_clock::now();

            auto keep_ids = shared_validator->upsertAndPruneJobs(
                job,
                std::chrono::seconds(config.template_expiry_seconds())
            );
            for (const auto& s : active_solution_queue) {
                keep_ids.insert(s.job_id);
            }
            templateClient.retainTemplates(keep_ids);
            auto job_bytes = serialize_job(job);

            if (is_new_tip && update_reason != "initial") {
                SL_LOG_INFO("[IPC] Template update received: height=" << job.height
                            << " job_id=" << job.job_id
                            << " reward=" << job.block_reward_remaining << " sats (NEW BLOCK TIP)");
            } else if (update_reason == "initial") {
                SL_LOG_INFO("[IPC] Initial block template: height=" << job.height
                            << " reward=" << job.block_reward_remaining << " sats ("
                            << job_bytes.size() << " bytes)");
            } else if (update_reason.empty() || update_reason == "fee-increase") {
                SL_LOG_INFO("[IPC] Template update received: height=" << job.height
                            << " job_id=" << job.job_id
                            << " reward=" << job.block_reward_remaining << " sats (FEE INCREASE >= 50k sats)");
            } else {
                SL_LOG_DEBUG("[IPC] " << update_reason << ": height=" << job.height
                             << " job_id=" << job.job_id
                             << " reward=" << job.block_reward_remaining << " sats");
            }

            auto tip_target = stratum_local::target_from_nbits(job.nbits);
            for (auto& worker : workers) {
                worker->server->setNetworkTarget(tip_target);
            }
            broadcast_job(job_bytes);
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
                template_executor.store(nullptr);
                my_t_exec = nullptr;
                if (templateClient.connect()) {
                    SL_LOG_INFO("[IPC] Connected to Bitcoin Core!");
                    my_t_exec = kj::getCurrentThreadExecutor().addRef();
                    template_executor.store(my_t_exec.get());
                    auto job_opt = templateClient.createNewBlock();
                    if (job_opt) {
                        apply_server_policy(*job_opt);

                        // If server payouts are configured, verify candidate coinbase with Bitcoin Core checkBlock!
                        if (!config.payouts.empty()) {
                            std::vector<uint8_t> dummy_miner_vouts;
                            uint16_t dummy_miner_vout_count = 0;
                            if (job_opt->block_reward_remaining > 0) {
                                dummy_miner_vout_count = 1;
                                uint64_t miner_sats = static_cast<uint64_t>(job_opt->block_reward_remaining);
                                for (int b = 0; b < 8; ++b) dummy_miner_vouts.push_back(static_cast<uint8_t>((miner_sats >> (8 * b)) & 0xff));
                                dummy_miner_vouts.push_back(22); // CompactSize len
                                dummy_miner_vouts.push_back(0x00); dummy_miner_vouts.push_back(0x14); // P2WPKH
                                dummy_miner_vouts.insert(dummy_miner_vouts.end(), 20, 0x11); // dummy 20-byte hash
                            }

                            auto ext_cb = stratum_local::assemble_extended_coinbase(
                                job_opt->coinbase_version,
                                job_opt->script_sig_head,
                                job_opt->script_sig_tail,
                                {},
                                job_opt->template_graffiti,
                                {},
                                dummy_miner_vouts,
                                dummy_miner_vout_count,
                                job_opt->template_vouts,
                                job_opt->template_vout_count,
                                job_opt->witness_reserved,
                                job_opt->coinbase_sequence,
                                job_opt->coinbase_lock_time
                            );
                            auto leg_cb = stratum_local::assemble_legacy_coinbase(
                                job_opt->coinbase_version,
                                job_opt->script_sig_head,
                                job_opt->script_sig_tail,
                                {},
                                job_opt->template_graffiti,
                                {},
                                dummy_miner_vouts,
                                dummy_miner_vout_count,
                                job_opt->template_vouts,
                                job_opt->template_vout_count,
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

                        handle_new_template(*job_opt, "initial", /*policy_already_applied=*/true);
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
                                << it->attempts << " attempts) at height " << it->height
                                << " last_reason=" << it->last_reason
                                << " last_debug=" << it->last_debug);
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
                stratum_local::SubmitSolutionResult result;
                try {
                    result = templateClient.submitSolution(it->job_id, it->version, it->timestamp, it->nonce, it->coinbase);
                } catch (const std::exception& e) {
                    result.status = stratum_local::SubmitStatus::IPC_ERROR;
                    result.reason = std::string("exception: ") + e.what();
                }
                it->last_reason = result.reason;
                it->last_debug = result.debug;

                switch (result.status) {
                case stratum_local::SubmitStatus::ACCEPTED:
                    SL_LOG_INFO("🏆 [WINNING BLOCK] Solution accepted by Bitcoin Core and relayed to P2P network!");
                    if (it->promise) it->promise->set_value(true);
                    it = active_solution_queue.erase(it);
                    break;
                case stratum_local::SubmitStatus::DUPLICATE:
                    SL_LOG_INFO("🏆 [WINNING BLOCK] Solution already accepted by Bitcoin Core (duplicate); "
                                "no retry needed.");
                    if (it->promise) it->promise->set_value(true);
                    it = active_solution_queue.erase(it);
                    break;
                case stratum_local::SubmitStatus::REJECTED:
                    SL_LOG_ERROR("[SOLUTION QUEUE] Bitcoin Core rejected the solution at height "
                                 << it->height << " (reason=" << result.reason
                                 << ", debug=" << result.debug << "); not retrying.");
                    if (it->promise) it->promise->set_value(false);
                    it = active_solution_queue.erase(it);
                    break;
                case stratum_local::SubmitStatus::INCONCLUSIVE:
                case stratum_local::SubmitStatus::IPC_ERROR:
                    SL_LOG_WARN("[SOLUTION QUEUE] Upstream submitSolution inconclusive/pending (reason="
                                << result.reason << ", debug=" << result.debug
                                << "). Retrying (attempt " << it->attempts << ")...");
                    it->next_attempt = now_sol + std::chrono::milliseconds(150 * it->attempts);
                    ++it;
                    break;
                }
            }

            // Stream new templates as blockchain tip advances or fees increase by >= fee_threshold sats
            double wait_timeout = active_solution_queue.empty() ? config.template_interval_s : 0.05;
            auto next_job = templateClient.waitNext(wait_timeout, config.fee_threshold);
            if (next_job) {
                last_watchdog = std::chrono::steady_clock::now();
                handle_new_template(*next_job, "fee-increase");
            } else if (templateClient.isConnected()) {
                // If template_interval_s elapsed without tip change or fee increase >= 50k sats:
                // Pull a fresh block template to refresh timestamp and mempool, and broadcast.
                // This keeps miner pipelines active and resets the 60s miner watchdog!
                auto now = std::chrono::steady_clock::now();
                if (now - last_watchdog >= std::chrono::duration<double>(config.template_interval_s)) {
                    last_watchdog = now;
                    auto fresh_job = templateClient.createNewBlock();
                    if (fresh_job) {
                        handle_new_template(*fresh_job, "Periodic watchdog refresh broadcasted");
                    }
                }
            }
        }
        template_executor.store(nullptr);
        my_t_exec = nullptr;
        g_template_client.store(nullptr);
        templateClient.interruptWait();
        templateClient.disconnect();
    });

    stratum_local::MiningTickerTracker mining_ticker(std::chrono::seconds(60));

    while (g_running.load()) {
        size_t total_miners = 0;
        size_t total_observers = 0;
        double total_hashrate = 0.0;
        double total_diff = 0.0;
        for (const auto& worker : workers) {
            auto w_stats = worker->server->getMiningStats();
            total_miners += w_stats.active_miners;
            total_observers += w_stats.active_observers;
            total_hashrate += w_stats.estimated_hashrate_h_s;
            total_diff += w_stats.total_difficulty_accepted;
        }

        uint64_t cur_acc = shared_validator->totalSharesAccepted();
        uint64_t cur_rej = shared_validator->totalSharesRejected();
        uint32_t tip = g_last_tip_height.load(std::memory_order_relaxed);

        mining_ticker.maybeTick(
            total_miners,
            total_observers,
            total_hashrate,
            cur_acc,
            cur_rej,
            tip,
            total_diff);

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

    // Wake templateThread out of its Bitcoin Core waitNext() IPC immediately
    const auto* exec = template_executor.load();
    auto* client = g_template_client.load();
    if (exec && exec->isLive() && client) {
        try {
            exec->executeAsync([client]() {
                client->interruptWait();
            }).detach([](kj::Exception&&) {});
        } catch (...) {}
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

    // Drain main thread event loop
    waitScope.poll();

    return 0;
}
