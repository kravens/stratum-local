#include "stratum-local/tcp_server.h"
#include "stratum-local/validator.h"
#include "stratum-local/job.h"
#include "stratum-local/multicast.h"
#include "stratum-local/ipc/mining_client.h"
#include "stratum-local/common.h"
#include "stratum-local/config.h"
#include "stratum-local/daemon_runner.h"
#include "stratum-local/framing.h"
#include "stratum-local/message_validator.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>

#include <thread>
#include <atomic>
#include <chrono>
#include <vector>
#include <deque>
#include <future>
#include <mutex>
#include <algorithm>
#include <condition_variable>
#include <map>
#include <unordered_set>
#include <unistd.h>

namespace {

std::atomic<uint32_t> g_last_tip_height{0};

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

} // anonymous namespace

int main(int argc, char* argv[]) {
    stratum_local::ServerConfig config;
    std::string err_msg;
    if (!stratum_local::load_server_config(argc, argv, config, err_msg)) {
        if (err_msg == "help") return 0;
        SL_LOG_ERROR("[CONFIG] " << err_msg);
        return 1;
    }

    stratum_local::DaemonSignalWatcher::install();

    std::string sha_impl = stratum_local::init_crypto();

    SL_LOG_STARTUP("sl-server: Stratum Local Server");
    char magic_hex[16];
    snprintf(magic_hex, sizeof(magic_hex), "0x%08x", config.magic);
    SL_LOG_STARTUP("  Network Magic             : " << magic_hex);
    SL_LOG_STARTUP("  Log Level                 : " << stratum_local::log_level_to_string(config.log_level));
    if (!config.identity.empty()) {
        SL_LOG_STARTUP("  Server Identity           : " << config.identity);
    }
    SL_LOG_STARTUP("  Server Agent              : " << config.server_agent);
    if (!config.config_file_path.empty()) {
        SL_LOG_STARTUP("  Config File               : " << config.config_file_path);
    }
    if (config.listen_endpoints.empty()) {
        SL_LOG_STARTUP("  Listeners                 : DISABLED");
    }
    for (const auto& ep : config.listen_endpoints) {
        SL_LOG_STARTUP("  Listener                  : " << ep.to_string());
    }
    if (config.enable_multicast) {
        SL_LOG_STARTUP("  UDP Multicast             : ENABLED (" << config.mcast_group << ":" << config.mcast_port << ", TTL=" << static_cast<int>(config.mcast_ttl) << ")");
    } else {
        SL_LOG_STARTUP("  UDP Multicast             : DISABLED");
    }
    SL_LOG_STARTUP("  Bitcoin Core IPC          : " << config.socket_path);
    SL_LOG_STARTUP("  Template Interval         : " << config.template_interval_s << "s (watchdog & wait timeout)");
    SL_LOG_STARTUP("  Template Expiry Window    : " << config.template_expiry_seconds() << "s (max(120s, 3 intervals) same-tip retention)");
    if (config.fee_threshold == std::numeric_limits<int64_t>::max()) {
        SL_LOG_STARTUP("  Fee Threshold             : DISABLED (tip changes only)");
    } else {
        SL_LOG_STARTUP("  Fee Threshold             : " << config.fee_threshold << " sats");
    }
    SL_LOG_STARTUP("  Validation Cache          : " << config.val_cache_size << " scripts (LRU)");
    SL_LOG_STARTUP("  Unallocated Funds         : " << (config.allow_unallocated ? "ALLOWED (unallocated funds permitted)" : "DISALLOWED (shares leaving unallocated funds rejected)"));
    SL_LOG_STARTUP("  Non-standard Payouts      : " << (config.allow_non_standard_payouts ? "ALLOWED (non-standard scripts permitted)" : "DISALLOWED (standard scripts only)"));
    SL_LOG_STARTUP("  SHA-256 Acceleration      : " << sha_impl);
    SL_LOG_STARTUP("  Workers                   : " << config.workers << (config.workers == 1 ? " (single reactor)" : " (SO_REUSEPORT multi-reactor)"));
    SL_LOG_STARTUP("  Coinbase Reserved Weight  : starts at "
                   << std::min(config.block_reserved_weight_max,
                               stratum_local::DEFAULT_BLOCK_RESERVED_WEIGHT)
                   << " WU, floor " << stratum_local::MIN_BLOCK_RESERVED_WEIGHT
                   << " WU, max " << config.block_reserved_weight_max
                   << " WU (sized from reported need + 332 WU)");
    SL_LOG_STARTUP("  Min PoW Difficulty        : " << stratum_local::format_difficulty(config.vardiff.min_difficulty));
    SL_LOG_STARTUP("  Target Share Interval     : " << config.vardiff.target_share_interval_s << "s");
    SL_LOG_STARTUP("  Retarget Interval         : " << config.vardiff.retarget_interval_s << "s (cooldown & grace)");
    SL_LOG_STARTUP("  Vardiff Trigger Interval  : " << config.vardiff.vardiff_trigger_interval_s << "s");
    SL_LOG_STARTUP("  Initial Difficulty        : " << stratum_local::format_difficulty(config.vardiff.initial_difficulty));
    if (config.max_hashrate > 0) {
        SL_LOG_STARTUP("  Worker Hashrate Cap       : " << stratum_local::format_hashrate(static_cast<double>(config.max_hashrate)));
    }
    if (config.vardiff.max_difficulty < 1e15) {
        SL_LOG_STARTUP("  Max Difficulty            : " << stratum_local::format_difficulty(config.vardiff.max_difficulty));
    }
    SL_LOG_STARTUP("  Inactivity Timeout        : " << config.inactivity_timeout_seconds << "s");
    if (!config.graffiti.empty()) {
        SL_LOG_STARTUP("  Server Graffiti           : \"" << config.graffiti << "\"");
    }
    if (!config.payouts.empty()) {
        SL_LOG_STARTUP("  Server Payouts (" << config.payouts.size() << ")        :");
        for (const auto& p : config.payouts) {
            std::ostringstream payout;
            payout << "    - " << p.address << " (";
            if (p.type == stratum_local::PayoutType::FIXED_SATS) {
                payout << p.value << " sats fixed)";
            } else if (p.type == stratum_local::PayoutType::BASIS_POINTS) {
                payout << (static_cast<double>(p.value) / 100.0) << "% / " << p.value << " bps)";
            } else {
                payout << (static_cast<double>(p.value) / 10000.0) << "% / " << p.value << " ppm)";
            }
            SL_LOG_STARTUP(payout.str());
        }
    }

    auto ioContext = kj::setupAsyncIo();
    auto& waitScope = ioContext.waitScope;
    auto& timer = ioContext.provider->getTimer();

    stratum_local::VardiffConfig vardiff_cfg = config.vardiff;
    if (config.max_hashrate > 0 && vardiff_cfg.max_difficulty >= 1e15) {
        double max_d = stratum_local::difficulty_for_hashrate(static_cast<double>(config.max_hashrate), vardiff_cfg.target_share_interval_s) * 1.5;
        vardiff_cfg.max_difficulty = std::max(vardiff_cfg.min_difficulty, max_d);
    }
    auto shared_vardiff = std::make_shared<stratum_local::VardiffEngine>(vardiff_cfg);

    auto shared_validator = std::make_shared<stratum_local::StratumValidator>();
    shared_validator->setEnabled(true);
    shared_validator->setAllowUnallocated(config.allow_unallocated);
    shared_validator->setAllowNonStandardPayouts(config.allow_non_standard_payouts);
    shared_validator->setMinDifficulty(config.vardiff.min_difficulty);
    shared_validator->setMaxHashrate(config.max_hashrate);

    struct WorkerReactor {
        uint32_t id{0};
        std::shared_ptr<stratum_local::StratumServer> server;
        kj::Own<const kj::Executor> executor;
        std::thread thread;
    };
    std::vector<std::unique_ptr<WorkerReactor>> workers;

    // Coinbase weight reservation driven by the absolute need each downstream
    // restates on its shares. The reservation is max(reported need) + the 332 WU
    // block-header and transaction-count envelope, clamped to the node floor and
    // the configured ceiling. A raise rebuilds the template immediately; a drop
    // is adopted at the next scheduled build. Before the first report, or with
    // no downstream connected, the reservation holds the default so the initial
    // template still has room for miner additions.
    struct WeightReserveState {
        std::mutex mutex;
        uint32_t reserve{stratum_local::DEFAULT_BLOCK_RESERVED_WEIGHT};
        std::unordered_map<uint32_t, uint32_t> need_by_session;
        bool raise_pending{false};
        bool cap_warned{false};
        std::chrono::steady_clock::time_point last_cap_warn{};
    };
    WeightReserveState weight_reserve;

    // Session IDs come from a process-wide counter, so they identify a report
    // across worker reactors without a reactor dimension.

    // Floor reservation from server-configured --payout rules so large static
    // payout plans (up to a full block) fit on the initial template before any
    // downstream session submits a share.
    uint64_t configured_payout_bytes = 0;
    for (const auto& r : config.payouts) {
        configured_payout_bytes += 8 + stratum_local::compact_size_len(r.script_pubkey.size()) + r.script_pubkey.size();
    }
    const uint64_t configured_payout_floor_need = config.payouts.empty() ? 0 :
        (120ULL + config.graffiti.size() + configured_payout_bytes
         + stratum_local::compact_size_len(config.payouts.size() + 2)) * 4ULL
        + 36ULL + 244ULL;

    // Both helpers require weight_reserve.mutex.
    auto max_session_need_locked = [&]() -> uint32_t {
        uint32_t max_need = 0;
        for (const auto& entry : weight_reserve.need_by_session) {
            max_need = std::max(max_need, entry.second);
        }
        return max_need;
    };
    auto reserve_for_need_locked = [&](uint32_t max_need) -> uint32_t {
        const uint64_t default_floor = std::max<uint64_t>(
            stratum_local::DEFAULT_BLOCK_RESERVED_WEIGHT,
            configured_payout_floor_need > 0
                ? configured_payout_floor_need + stratum_local::kCoinbaseEnvelopeWeightWu
                : 0);
        const uint64_t needed = (max_need == 0)
            ? default_floor
            : std::max<uint64_t>(configured_payout_floor_need, max_need) + stratum_local::kCoinbaseEnvelopeWeightWu;
        return static_cast<uint32_t>(std::min<uint64_t>(
            std::max<uint64_t>(needed, stratum_local::MIN_BLOCK_RESERVED_WEIGHT),
            config.block_reserved_weight_max));
    };
    weight_reserve.reserve = reserve_for_need_locked(0);

    stratum_local::MulticastBroadcaster mcast;
    if (config.enable_multicast) {
        if (!mcast.init(config.mcast_group, config.mcast_port, config.mcast_ttl)) {
            SL_LOG_WARN("[MCAST] Failed to initialize UDP multicast broadcaster on "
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
    struct TemplateThreadHandle {
        std::mutex mutex;
        kj::Maybe<kj::Own<const kj::Executor>> executor{nullptr};
        stratum_local::MiningClient* client{nullptr};
    };
    auto template_handle = std::make_shared<TemplateThreadHandle>();
    auto wake_template_thread = [template_handle]() {
        kj::Maybe<kj::Own<const kj::Executor>> exec_ref{nullptr};
        {
            std::lock_guard<std::mutex> lock(template_handle->mutex);
            KJ_IF_MAYBE(e, template_handle->executor) {
                if (template_handle->client != nullptr && (*e)->isLive()) {
                    exec_ref = (*e)->addRef();
                }
            }
        }
        KJ_IF_MAYBE(e, exec_ref) {
            try {
                (*e)->executeAsync([template_handle]() {
                    std::lock_guard<std::mutex> lock(template_handle->mutex);
                    if (template_handle->client != nullptr) {
                        template_handle->client->interruptWait();
                    }
                }).detach([](kj::Exception&&) {});
            } catch (...) {}
        }
    };

    std::mutex val_mutex;
    stratum_local::LruCache<std::string, stratum_local::ScriptValidationEntry> val_cache(config.val_cache_size);
    std::unordered_set<std::string> in_flight_keys;

    // Records a session's coinbase need: the weight it restates on a share plus
    // the weight the validator measures for the coinbase it actually built.
    // Callers pass the larger of the two for an accepted share. A reservation
    // that has to grow is published right away by waking the template thread; a
    // reservation that can shrink waits for the next scheduled template build.
    auto note_session_need = [&](uint32_t session_id, uint32_t need) {
        if (need == 0) {
            return;
        }
        uint32_t max_need = 0;
        uint32_t next_reserve = 0;
        bool warn_cap = false;
        {
            std::lock_guard<std::mutex> lock(weight_reserve.mutex);
            auto [it, inserted] = weight_reserve.need_by_session.try_emplace(session_id, need);
            if (!inserted && it->second == need) {
                return;
            }
            it->second = need;
            max_need = max_session_need_locked();
            const uint32_t needed = reserve_for_need_locked(max_need);
            if (needed <= weight_reserve.reserve) {
                return;
            }
            weight_reserve.reserve = needed;
            weight_reserve.raise_pending = true;
            next_reserve = needed;
            if (next_reserve >= config.block_reserved_weight_max) {
                const auto now = std::chrono::steady_clock::now();
                if (!weight_reserve.cap_warned ||
                    now - weight_reserve.last_cap_warn >= std::chrono::seconds(60)) {
                    weight_reserve.cap_warned = true;
                    weight_reserve.last_cap_warn = now;
                    warn_cap = true;
                }
            }
        }
        if (warn_cap) {
            SL_LOG_WARN("[JOB] Session coinbase need " << max_need << " WU reaches blockreservedweightmax "
                        << config.block_reserved_weight_max
                        << " WU; downstream payouts beyond it will be folded.");
        }
        SL_LOG_INFO("[JOB] Downstream needs " << max_need << " WU coinbase; raising reservation to "
                    << next_reserve << " WU");
        wake_template_thread();
    };

    auto forget_session_need = [&](uint32_t session_id) {
        std::lock_guard<std::mutex> lock(weight_reserve.mutex);
        weight_reserve.need_by_session.erase(session_id);
    };

    // Every share that reaches coinbase assembly reports its measured weight,
    // including shares the current budget rejects. That measurement is a floor
    // on the session's need, so an under-reported need cannot keep the
    // reservation below the coinbase the session actually builds.
    shared_validator->setObservedCoinbaseWeightCallback(
        [&](uint32_t session_id, uint32_t coinbase_weight) {
            note_session_need(session_id, coinbase_weight);
        });

    // Node-specific consensus pre-validation cache & winning solution relay handler
    // (6-layer protocol share validation is performed by StratumServer::m_validator)
    auto handle_validated_share = [&](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession> session,
        const stratum_local::ValidatedShare& val
    ) -> stratum_local::StratumServer::ShareResult {
        const auto& user_identity = session->user_identity;
        const auto& job = val.job;

        note_session_need(session->session_id,
                          std::max(share.getCoinbaseWeightNeed(), val.coinbase_weight));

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
                                << " tasks); provisionally accepting share for worker="
                                << stratum_local::sanitize_log_field(user_identity));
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
                            << " worker=" << (user_identity.empty() ? "unknown" : stratum_local::sanitize_log_field(user_identity))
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
            wake_template_thread();
            SL_LOG_INFO("[SHARE ACCEPTED] share=" << static_cast<unsigned int>(share.getShareId())
                        << " worker=" << stratum_local::sanitize_log_field(user_identity)
                        << " job=" << job.job_id
                        << " nonce=0x" << std::hex << share.getNonce() << std::dec
                        << " diff=" << stratum_local::format_difficulty(target_diff)
                        << " share_diff=" << stratum_local::format_difficulty(val.share_diff)
                        << stats_str
                        << " network_target=queued_for_relay");
            return {stratum::capnp::ShareStatus::ACCEPTED, "", true, new_target_opt, val.target_diff};
        }

        SL_LOG_DEBUG("[SHARE ACCEPTED] share=" << static_cast<unsigned int>(share.getShareId())
                     << " worker=" << stratum_local::sanitize_log_field(user_identity)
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

    uint16_t primary_tcp_port = 0;
    for (const auto& ep : config.listen_endpoints) {
        if (ep.type == stratum_local::EndpointType::TCP) {
            primary_tcp_port = ep.port;
            break;
        }
    }

    // Share one thread-safe PrefixSlicer across all SO_REUSEPORT workers so
    // live sessions never receive duplicate sessionExtranonce prefixes (BIP §4.2).
    auto shared_slicer = std::make_shared<stratum_local::PrefixSlicer>(
        std::vector<uint8_t>{}, 8, 1, 0);

    workers.reserve(num_workers);
    for (uint32_t i = 0; i < num_workers; ++i) {
        auto worker = std::make_unique<WorkerReactor>();
        worker->id = i;
        worker->server = std::make_shared<stratum_local::StratumServer>(primary_tcp_port);
        init_stratum_server(*worker->server, {
            .server_identity = config.identity,
            .server_agent = config.server_agent,
            .magic = config.magic,
            .inactivity_timeout_seconds = config.inactivity_timeout_seconds,
            .vardiff = shared_vardiff,
            .validator = shared_validator,
            .slicer = shared_slicer,
            .max_hashrate = config.max_hashrate,
            .enable_mining_ticker = false,
        });

        worker->server->setValidatedShareCallback(handle_validated_share);
        worker->server->setDisconnectCallback(forget_session_need);
        // Downstreams that report no hashrate (routers, pools) still need the
        // starting target, otherwise they forward shares the session rejects.
        worker->server->setInitialTargetForZeroNominal(true);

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
                        SL_LOG_DEBUG("[NET] worker=" << worker_idx << " task exception: "
                                     << stratum_local::sanitize_log_field(exception.getDescription().cStr(), 512));
                    }
                };
#pragma GCC diagnostic pop

                WorkerErrorHandler errorHandler(idx);
                kj::TaskSet tasks(errorHandler);

                // 1. Bind every configured listener. TCP listeners use
                // SO_REUSEPORT per worker; UNIX sockets bind on worker 0 only.
                std::vector<kj::Own<kj::ConnectionReceiver>> listeners;
                std::vector<kj::Promise<void>> accept_promises;
                for (const auto& ep : config.listen_endpoints) {
                    if (ep.type == stratum_local::EndpointType::UNIX_SOCKET) {
                        if (idx != 0) continue;
                        try {
                            listeners.push_back(ep.listen(ioCtx).wait(w_waitScope));
                            SL_LOG_INFO("[NET] worker=" << idx << " Listening: peer=" << ep.to_string()
                                        << " role=downstream proto=stratum-local transport=unix");
                        } catch (const std::exception& e) {
                            SL_LOG_WARN("[NET] Failed to bind UNIX domain socket " << ep.to_string() << ": "
                                        << stratum_local::sanitize_log_field(e.what(), 512));
                            continue;
                        } catch (const kj::Exception& e) {
                            SL_LOG_WARN("[NET] Failed to bind UNIX domain socket " << ep.to_string() << ": "
                                        << stratum_local::sanitize_log_field(e.getDescription().cStr(), 512));
                            continue;
                        }
                    } else if (ep.port > 0) {
                        listeners.push_back(stratum_local::create_reuseport_listener(
                            *ioCtx.lowLevelProvider, ep.host_or_path, ep.port
                        ));
                        SL_LOG_INFO("[NET] worker=" << idx << " Listening: peer=" << ep.to_string()
                                    << " role=downstream proto=stratum-local transport=tcp");
                    } else {
                        continue;
                    }

                    auto& bound = *listeners.back();
                    accept_promises.push_back(
                        stratum_local::runServerAcceptLoop(bound, *w_ptr->server, &tasks)
                            .eagerlyEvaluate([idx](kj::Exception&& e) {
                                SL_LOG_ERROR("[NET] worker=" << idx << " accept error: "
                                             << stratum_local::sanitize_log_field(e.getDescription().cStr(), 512));
                            }));
                }

                startup_promises[idx].set_value(true);

                while (stratum_local::DaemonSignalWatcher::is_running()) {
                    w_ptr->server->processPendingBroadcasts();
                    w_timer.afterDelay(10 * kj::MILLISECONDS).wait(w_waitScope);
                }

                // Cleanly cancel accept loops and background session tasks
                accept_promises.clear();
                tasks.clear();
                for (const auto& ep : config.listen_endpoints) {
                    if (idx == 0 && ep.type == stratum_local::EndpointType::UNIX_SOCKET &&
                        !ep.host_or_path.empty() && ep.host_or_path.front() != '@') {
                        unlink(ep.host_or_path.c_str());
                    }
                }
                listeners.clear();

                // Drop executor reference and drain remaining events
                w_ptr->executor = nullptr;
                w_waitScope.poll();
            } catch (const std::exception& e) {
                SL_LOG_ERROR("[FATAL] worker=" << idx << ": " << e.what());
                try { startup_promises[idx].set_value(false); } catch (...) {}
            } catch (const kj::Exception& e) {
                SL_LOG_ERROR("[FATAL] worker=" << idx << " KJ: "
                             << stratum_local::sanitize_log_field(e.getDescription().cStr(), 1024));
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
        SL_LOG_ERROR("[FATAL] One or more worker reactor threads failed to start.");
        stratum_local::DaemonSignalWatcher::request_stop();
        for (auto& w : workers) {
            if (w->thread.joinable()) w->thread.join();
        }
        return 1;
    }

    SL_LOG_INFO("[NET] Listeners bound: count=" << config.listen_endpoints.size()
                << " workers=" << num_workers
                << " reuseport=" << (num_workers == 1 ? "false" : "true"));


    // 1. Dedicated Consensus Pre-Validation IPC Thread (validationClient)
    // Runs an isolated Cap'n Proto connection and event loop that NEVER calls waitNext(),
    // guaranteeing immediate 1-3ms checkBlock responses.
    std::thread valThread([&]() {
        stratum_local::MiningClient validationClient(config.socket_path);
        validationClient.setBlockReservedWeight(stratum_local::MIN_BLOCK_RESERVED_WEIGHT);

        while (stratum_local::DaemonSignalWatcher::is_running() && !validationClient.isConnected()) {
            if (validationClient.connect()) {
                SL_LOG_INFO("[IPC] Consensus validation client connected to Bitcoin Core!");
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        while (stratum_local::DaemonSignalWatcher::is_running()) {
            std::vector<ValidationTask> tasks;
            {
                std::unique_lock<std::mutex> lock(val_task_mutex);
                val_cv.wait_for(lock, std::chrono::milliseconds(100), [&]() {
                    return !pending_validations.empty() || !stratum_local::DaemonSignalWatcher::is_running();
                });
                if (!stratum_local::DaemonSignalWatcher::is_running()) break;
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
        {
            std::lock_guard<std::mutex> lock(template_handle->mutex);
            template_handle->client = &templateClient;
        }

        auto reserve_snapshot = [&]() -> uint32_t {
            std::lock_guard<std::mutex> lock(weight_reserve.mutex);
            return weight_reserve.reserve;
        };
        auto raise_is_pending = [&]() -> bool {
            std::lock_guard<std::mutex> lock(weight_reserve.mutex);
            return weight_reserve.raise_pending;
        };
        auto clear_raise_pending = [&]() {
            std::lock_guard<std::mutex> lock(weight_reserve.mutex);
            weight_reserve.raise_pending = false;
        };
        // Adopts a smaller session need at a scheduled build. Raises never wait
        // for this path; they wake the template thread as soon as they arrive.
        auto adopt_needed_reserve = [&]() -> uint32_t {
            std::lock_guard<std::mutex> lock(weight_reserve.mutex);
            const uint32_t needed = reserve_for_need_locked(max_session_need_locked());
            if (needed < weight_reserve.reserve) {
                SL_LOG_INFO("[JOB] Coinbase weight reserve " << weight_reserve.reserve
                            << " -> " << needed << " WU (downstream coinbase need)");
                weight_reserve.reserve = needed;
            }
            return weight_reserve.reserve;
        };
        templateClient.setBlockReservedWeight(reserve_snapshot());
        uint32_t last_height = 0;
        std::array<uint8_t, 32> last_prev_hash{};
        auto last_watchdog = std::chrono::steady_clock::now();

        auto apply_server_policy = [&](stratum_local::MiningJobData& job) {
            stratum_local::apply_server_policy(config, job);
        };

        auto broadcast_job = [&](const std::vector<uint8_t>& job_bytes) {
            if (job_bytes.size() > stratum_local::MAX_FRAME_SIZE) {
                SL_LOG_ERROR("[JOB] Refusing to broadcast MiningJob: payload exceeds 1 MiB ceiling (" << job_bytes.size() << " bytes)");
                return;
            }
            auto shared_job = stratum_local::makeJobBuffer(job_bytes);
            for (auto& worker : workers) {
                worker->server->queueBroadcast(shared_job);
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
            auto job_bytes = stratum_local::serialize_mining_job(job);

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

        while (stratum_local::DaemonSignalWatcher::is_running()) {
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
                {
                    std::lock_guard<std::mutex> lock(template_handle->mutex);
                    template_handle->executor = nullptr;
                }
                if (templateClient.connect()) {
                    SL_LOG_INFO("[IPC] Connected to Bitcoin Core!");
                    {
                        std::lock_guard<std::mutex> lock(template_handle->mutex);
                        template_handle->executor = kj::getCurrentThreadExecutor().addRef();
                    }
                    templateClient.setBlockReservedWeight(reserve_snapshot());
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
                                    stratum_local::DaemonSignalWatcher::request_stop();
                                    return;
                                }
                            } else {
                                SL_LOG_INFO("[IPC] Verified server payouts ACCEPTED by Bitcoin Core consensus!");
                            }
                        }

                        handle_new_template(*job_opt, "initial", /*policy_already_applied=*/true);
                        clear_raise_pending();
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
                    SL_LOG_INFO("[WINNING BLOCK] Solution accepted by Bitcoin Core and relayed to P2P network!");
                    if (it->promise) it->promise->set_value(true);
                    it = active_solution_queue.erase(it);
                    break;
                case stratum_local::SubmitStatus::DUPLICATE:
                    SL_LOG_INFO("[WINNING BLOCK] Solution already accepted by Bitcoin Core (duplicate); "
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

            // Stream new templates as blockchain tip advances or fees increase by
            // >= fee_threshold sats. waitNext() rebuilds with the retained template's
            // captured reservation, so a changed reservation needs createNewBlock().
            const uint32_t reserve_used = reserve_snapshot();
            if (reserve_used != templateClient.getTemplateReserve()) {
                const bool raised = raise_is_pending();
                templateClient.setBlockReservedWeight(reserve_used);
                auto fresh_job = templateClient.createNewBlock();
                if (fresh_job) {
                    handle_new_template(*fresh_job,
                                        raised ? "Coinbase weight raise" : "Coinbase weight change");
                    clear_raise_pending();
                }
            } else {
                double wait_timeout = active_solution_queue.empty() ? config.template_interval_s : 0.05;
                auto next_job = templateClient.waitNext(wait_timeout, config.fee_threshold);
                if (next_job) {
                    last_watchdog = std::chrono::steady_clock::now();
                    handle_new_template(*next_job, "fee-increase");
                    clear_raise_pending();
                } else if (templateClient.isConnected()) {
                    // If template_interval_s elapsed without tip change or fee increase >= 50k sats:
                    // Pull a fresh block template to refresh timestamp and mempool, and broadcast.
                    // This keeps miner pipelines active and resets the 60s miner watchdog!
                    auto now = std::chrono::steady_clock::now();
                    if (now - last_watchdog >= std::chrono::duration<double>(config.template_interval_s)) {
                        last_watchdog = now;
                        templateClient.setBlockReservedWeight(adopt_needed_reserve());
                        auto fresh_job = templateClient.createNewBlock();
                        if (fresh_job) {
                            handle_new_template(*fresh_job, "Periodic watchdog refresh broadcasted");
                            clear_raise_pending();
                        }
                    }
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(template_handle->mutex);
            template_handle->executor = nullptr;
            template_handle->client = nullptr;
        }
        templateClient.interruptWait();
        templateClient.disconnect();
    });

    stratum_local::MiningTickerTracker mining_ticker(std::chrono::seconds(60));

    while (stratum_local::DaemonSignalWatcher::is_running()) {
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

    SL_LOG_INFO("[SHUTDOWN] Stopping sl-server...");
    stratum_local::DaemonSignalWatcher::request_stop();

    // Stop background IPC worker threads first so no new jobs or validations are dispatched
    val_cv.notify_all();
    if (valThread.joinable()) {
        valThread.join();
    }

    // Wake templateThread out of its Bitcoin Core waitNext() IPC immediately
    wake_template_thread();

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

    SL_LOG_INFO("[SHUTDOWN] sl-server terminated cleanly");
    return 0;
}
