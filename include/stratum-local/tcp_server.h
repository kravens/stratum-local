#pragma once

#include "stratum-local/common.h"
#include "stratum-local/mining_client.h"
#include "stratum-local/prefix_slicer.h"
#include "stratum-local/vardiff.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>

#include <unordered_map>
#include <unordered_set>
#include <map>
#include <memory>
#include <atomic>
#include <mutex>
#include <functional>
#include <vector>
#include <array>
#include <string>
#include <optional>
#include <chrono>

namespace stratum_local {

// Creates an SO_REUSEPORT listening socket wrapped in a KJ ConnectionReceiver
kj::Own<kj::ConnectionReceiver> create_reuseport_listener(
    kj::LowLevelAsyncIoProvider& low_level,
    const std::string& bind_address,
    uint16_t port
);

struct ClientSession {
    uint32_t session_id{0};
    bool registered{false};
    std::string user_identity;
    uint64_t nominal_hash_rate{0};
    std::string user_agent;
    uint32_t worker_prefix{0};
    std::optional<SubAllocation> prefix_alloc;
    std::array<uint8_t, 32> target{};
    VardiffSessionState vardiff_state;
    kj::AsyncIoStream* stream{nullptr};
};

struct ValidatedShare {
    stratum::capnp::ShareStatus status{stratum::capnp::ShareStatus::ACCEPTED};
    std::string reason{"valid"};
    std::string detail;
    MiningJobData job;
    std::array<uint8_t, 80> header{};
    std::array<uint8_t, 32> header_hash{};
    std::array<uint8_t, 32> net_target{};
    std::vector<uint8_t> extended_cb;
    bool meets_network{false};
    double share_diff{0.0};
    double target_diff{0.0};
    uint64_t payout_total_sats{0};
};

// Thread-safe 6-layer protocol share validator & active job registry (BIP Sections 3 & 5)
class StratumValidator {
public:
    StratumValidator() = default;

    void setEnabled(bool enabled) { m_enabled.store(enabled, std::memory_order_relaxed); }
    bool isEnabled() const { return m_enabled.load(std::memory_order_relaxed); }

    void setDisallowUnallocatedFunds(bool disallow) { m_disallow_unallocated_funds = disallow; }
    bool getDisallowUnallocatedFunds() const { return m_disallow_unallocated_funds; }

    void setMinDifficulty(double min_diff) { m_min_difficulty = min_diff; }
    double getMinDifficulty() const { return m_min_difficulty; }

    void setMaxHashrate(uint64_t max_hashrate) { m_max_hashrate = max_hashrate; }
    uint64_t getMaxHashrate() const { return m_max_hashrate; }

    // Register or update an active job and prune expired/old-tip jobs.
    // Clears the per-tip duplicate share set whenever prev_hash advances.
    std::unordered_set<uint32_t> upsertAndPruneJobs(
        const MiningJobData& job,
        std::chrono::seconds expiry_dur = std::chrono::seconds(180));

    void upsertJob(const MiningJobData& job);
    std::optional<MiningJobData> getJob(uint32_t job_id) const;

    // Execute the 6-layer protocol share validation pipeline:
    //   1. Job Lookup & Tip Freshness
    //   2. Header & Prefix Bounds (LEB4 prefix, graffiti/scriptSig budget, BIP 320 mask, nTime)
    //   3. Payout Structural & Budget Checks
    //   4. Coinbase & Merkle Root Reconstruction + BIP 141 Weight Checks
    //   5. 80-Byte Block Header & SHA-256d Target Check (+ Pool Hashrate Cap)
    //   6. Per-Tip Duplicate Share Detection
    ValidatedShare validateShare(
        const stratum::capnp::SubmitShare::Reader& share,
        uint32_t worker_prefix,
        const std::array<uint8_t, 32>& session_target,
        const VardiffSessionState* vardiff_state,
        const std::shared_ptr<VardiffEngine>& vardiff,
        uint64_t max_hashrate_override = 0);

    void recordAcceptedShare() { m_total_shares_accepted.fetch_add(1, std::memory_order_relaxed); }
    void recordRejectedShare() { m_total_shares_rejected.fetch_add(1, std::memory_order_relaxed); }
    uint64_t totalSharesAccepted() const { return m_total_shares_accepted.load(std::memory_order_relaxed); }
    uint64_t totalSharesRejected() const { return m_total_shares_rejected.load(std::memory_order_relaxed); }

    static void logShareReject(
        uint32_t share_id,
        const std::string& user_identity,
        const std::string& reason,
        const std::string& detail = "");

private:
    std::atomic<bool> m_enabled{false};
    bool m_disallow_unallocated_funds{true};
    double m_min_difficulty{1.0};
    uint64_t m_max_hashrate{0};

    mutable std::mutex m_mutex;
    std::map<uint32_t, MiningJobData> m_active_jobs;
    std::array<uint8_t, 32> m_active_tip_prev_hash{};
    std::unordered_set<std::string> m_seen_share_hashes;

    std::atomic<uint64_t> m_total_shares_accepted{0};
    std::atomic<uint64_t> m_total_shares_rejected{0};
};

class StratumServer {
public:
    explicit StratumServer(uint16_t port = 3332);
    ~StratumServer();

    // Accept and register a new TCP stream
    kj::Promise<void> acceptSession(kj::Own<kj::AsyncIoStream> stream);

    // Handle an accepted raw TCP connection loop
    kj::Promise<void> handleConnection(kj::Own<kj::AsyncIoStream> stream, uint32_t session_id);

    // Cache latest block template for instant delivery to new registrants
    void setCurrentJob(std::vector<uint8_t> job_bytes);
    std::vector<uint8_t> getCurrentJob() const;

    // Set global network target for difficulty clamping
    void setNetworkTarget(std::array<uint8_t, 32> net_target);
    std::array<uint8_t, 32> getNetworkTarget() const;

    // Network P2P magic for RegisterResponse
    void setNetworkMagic(uint32_t magic) { m_network_magic = magic; }
    uint32_t getNetworkMagic() const { return m_network_magic; }

    // Vardiff engine management
    void setVardiffEngine(std::shared_ptr<VardiffEngine> engine);
    std::shared_ptr<VardiffEngine> getVardiffEngine() const;

    // 6-layer protocol share validator management
    void setValidator(std::shared_ptr<StratumValidator> validator);
    std::shared_ptr<StratumValidator> getValidator() const;

    // Hashrate cap policy (micro-miner pool support)
    void setMaxHashrate(uint64_t max_hashrate) { m_max_hashrate = max_hashrate; }
    uint64_t getMaxHashrate() const { return m_max_hashrate; }

    // Async timer for socket inactivity / handshake timeouts
    void setTimer(kj::Timer* timer) { m_timer = timer; }
    kj::Timer* getTimer() const { return m_timer; }
    void setInactivityTimeout(uint32_t seconds) { m_inactivity_timeout_seconds = seconds; }
    uint32_t getInactivityTimeout() const { return m_inactivity_timeout_seconds; }

    // Thread-safe broadcast queuing and processing on the event loop thread
    void queueBroadcast(std::vector<uint8_t> serialized_job);
    void processPendingBroadcasts();

    // Share submission callback
    struct ShareResult {
        stratum::capnp::ShareStatus status{stratum::capnp::ShareStatus::ACCEPTED};
        std::string reason{"valid"};
        bool block_found{false};
        std::optional<std::array<uint8_t, 32>> new_target{std::nullopt};
    };

    using ShareCallback = std::function<ShareResult(const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<ClientSession> session)>;
    void setShareCallback(ShareCallback cb) { m_share_callback = std::move(cb); }

    using ValidatedShareCallback = std::function<ShareResult(const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<ClientSession> session, const ValidatedShare& validated)>;
    void setValidatedShareCallback(ValidatedShareCallback cb) { m_validated_share_callback = std::move(cb); }

    using AsyncShareCallback = std::function<kj::Promise<ShareResult>(const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<ClientSession> session)>;
    void setAsyncShareCallback(AsyncShareCallback cb) { m_async_share_callback = std::move(cb); }

    using RegisterCallback = std::function<void(std::shared_ptr<ClientSession> session, const stratum::capnp::RegisterRequest::Reader& req)>;
    void setRegisterCallback(RegisterCallback cb) { m_register_callback = std::move(cb); }

    using CustomJobProvider = std::function<std::vector<uint8_t>(const ClientSession& session)>;
    void setCustomJobProvider(CustomJobProvider cb) { m_custom_job_provider = std::move(cb); }

    using DisconnectCallback = std::function<void(uint32_t session_id)>;
    void setDisconnectCallback(DisconnectCallback cb) { m_disconnect_callback = std::move(cb); }

    void broadcastToFilter(const std::vector<uint8_t>& job_bytes, std::function<bool(const ClientSession&)> filter);

    size_t activeClientCount() const;
    struct MiningStats {
        size_t active_workers{0};
        double estimated_hashrate_h_s{0.0};
    };
    MiningStats getMiningStats() const;
    std::string generatePrometheusMetrics() const;

    // Send a length-prefixed frame to a stream
    static kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, const void* data, size_t size);
    static kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, capnp::MessageBuilder& msg);

    static void resetClientIdCounter(uint64_t start_id = 1) { s_next_client_id.store(start_id); }

    // Forcibly disconnects all active sessions (e.g. server shutdown or failover testing)
    void disconnectAllSessions();

private:
    uint16_t m_port;
    inline static std::atomic<uint64_t> s_next_client_id{1};

    mutable std::mutex m_mutex;
    PrefixSlicer m_slicer{0, 8};
    std::unordered_map<uint32_t, std::shared_ptr<ClientSession>> m_sessions;
    std::vector<uint8_t> m_current_job;
    std::vector<std::vector<uint8_t>> m_pending_broadcasts;
    ShareCallback m_share_callback;
    ValidatedShareCallback m_validated_share_callback;
    AsyncShareCallback m_async_share_callback;
    RegisterCallback m_register_callback;
    CustomJobProvider m_custom_job_provider;
    DisconnectCallback m_disconnect_callback;
    std::shared_ptr<VardiffEngine> m_vardiff{std::make_shared<VardiffEngine>()};
    std::shared_ptr<StratumValidator> m_validator{std::make_shared<StratumValidator>()};
    std::array<uint8_t, 32> m_network_target{target_from_difficulty(1.0)};
    uint32_t m_network_magic{0xD9B4BEF9};
    uint64_t m_max_hashrate{0};
    kj::Timer* m_timer{nullptr};
    uint32_t m_inactivity_timeout_seconds{180};

    // Message dispatch
    kj::Promise<void> dispatchMessage(
        kj::AsyncIoStream& stream,
        std::shared_ptr<ClientSession> session,
        kj::ArrayPtr<const capnp::word> words);

    kj::Promise<void> handleRegister(
        kj::AsyncIoStream& stream,
        std::shared_ptr<ClientSession> session,
        const stratum::capnp::RegisterRequest::Reader& req);

    kj::Promise<void> handleSubmitShare(
        kj::AsyncIoStream& stream,
        std::shared_ptr<ClientSession> session,
        const stratum::capnp::SubmitShare::Reader& share);
};

using StratumTcpServer = StratumServer;

} // namespace stratum_local
