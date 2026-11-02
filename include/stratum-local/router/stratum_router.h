#pragma once

#include "stratum-local/config.h"
#include "stratum-local/endpoint.h"
#include "stratum-local/framing.h"
#include "stratum-local/job.h"
#include "stratum-local/logging.h"
#include "stratum-local/prefix_slicer.h"
#include "stratum-local/stratum_intermediary.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/upstream_connection.h"
#include "stratum-local/upstream_share_tracker.h"
#include "stratum-local/vardiff.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <kj/vector.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace stratum_local {

/**
 * Unified multi-upstream Stratum Local router.
 *
 * Priority and highest-reward selection each keep every upstream connected and
 * choose one active upstream for all sessions. Weighted mode also keeps every
 * session on one active upstream, but rotates that upstream as share work is
 * delivered, using Bresenham credits over work quanta. Every connected client
 * therefore receives the same job at any instant, which keeps job delivery
 * multicast-identical.
 *
 * All downstream jobs carry a router-local virtual job ID. The mapping keeps a
 * snapshot of the issuing template so delayed shares are reconstructed against
 * the job they were mined on, even after the active upstream changes.
 */
class StratumRouter : public kj::AsyncObject {
public:
    StratumRouter(kj::AsyncIoContext& context, RouterConfig config);
    ~StratumRouter();

    kj::Promise<void> start();
    void stop();

    size_t activeUpstreamIndex() const { return m_active_upstream_idx.load(); }
    bool isUpstreamConnected(size_t idx) const;
    size_t activeWorkersOnUpstream(size_t idx) const;
    uint64_t allocatedHashrateOnUpstream(size_t idx) const;
    RouterMode mode() const { return m_config.mode; }

    // Effective vardiff configuration used for downstream sessions.
    VardiffConfig vardiffConfig() const;

    // Advance the weighted rotation by one Bresenham tick. Public so tests can
    // drive the sequence deterministically.
    void rotateWeighted();

    // Account for accepted share work (in difficulty units). Once a full work
    // quantum has been delivered, advance the weighted rotation. Public so
    // tests can drive work-based rotation without mining real shares.
    void recordWeightedWork(double work);

    struct UpstreamState : IntermediaryUpstreamPeer {
        size_t index{0};
        RouterUpstreamConfig config;

        std::string name() const {
            return displayName("Upstream[" + std::to_string(index) + "]");
        }

        std::array<uint8_t, 32> last_prev_hash{};
        uint32_t last_height{0};
        uint64_t last_reward_sats{0};

        bool has_job{false};
        MiningJobData cached_job;
        std::vector<uint8_t> downstream_job;

        uint64_t allocated_hashrate{0};
        size_t worker_count{0};
    };

private:
    struct VirtualJobMapping {
        size_t upstream_idx{0};
        uint32_t real_job_id{0};
        std::shared_ptr<const MiningJobData> downstream_job;
        std::vector<uint8_t> router_graffiti;
    };

    struct SessionRoute {
        size_t upstream_idx{0};
        uint64_t nominal_hashrate{0};
    };

    struct RerouteMove {
        uint32_t session_id{0};
        size_t new_upstream_idx{0};
    };

    kj::AsyncIoContext& m_context;
    RouterConfig m_config;
    std::atomic<bool> m_running{true};

    std::vector<std::unique_ptr<UpstreamState>> m_upstreams;
    std::atomic<size_t> m_active_upstream_idx{0};
    uint32_t m_active_height{0};
    std::array<uint8_t, 32> m_active_prev_hash{};
    uint64_t m_active_reward_sats{0};

    // Virtual job mapping: virtual_job_id -> (issuing upstream, real job, downstream template snapshot)
    BoundedJobCache<VirtualJobMapping> m_virtual_jobs;

    // Session routes and per-upstream allocation counters
    mutable std::mutex m_routes_mutex;
    std::unordered_map<uint32_t, SessionRoute> m_session_routes;
    // Recently forwarded shares, so a miner retransmitting the same share under
    // another virtual job does not reach the pool twice.
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> m_forwarded_shares;
    std::chrono::steady_clock::time_point m_last_forwarded_prune{};
    std::vector<double> m_weight_credits;

    // Work-driven weighted rotation. Work is measured in difficulty units.
    double m_work_since_rotation{0.0};
    double m_work_quantum{0.0};
    std::chrono::steady_clock::time_point m_quantum_updated{};

    UpstreamShareTracker m_share_tracker;

    std::unique_ptr<StratumTcpServer> m_downstream_server;
    kj::Vector<kj::Own<kj::ConnectionReceiver>> m_downstream_receivers;

    // Upstream lifecycle
    kj::Promise<void> onUpstreamConnect(size_t idx, kj::AsyncIoStream& stream);
    kj::Promise<void> upstreamReadLoop(size_t idx, kj::AsyncIoStream& stream);
    void handleUpstreamMessage(size_t idx, const stratum::capnp::StratumMessage::Reader& msg);
    void onUpstreamDisconnect(size_t idx, bool was_connected);
    void advanceWeightedRotation(int64_t ticks);

    // Routing and arbitration
    // Caller must hold m_routes_mutex.
    size_t selectUpstreamLocked();
    size_t pickWeightedUpstreamLocked();
    size_t selectFleetFailover();
    void setActiveUpstream(size_t idx);
    // Scale the share interval to the smallest upstream's share of the split so
    // every upstream keeps receiving a steady supply of locally accepted shares.
    void applyVardiffForFleet();
    void moveRouteLocked(SessionRoute& route, size_t new_idx);
    void reassignOrphans(size_t publishing_idx);

    // Job caching and publication
    void cacheJob(size_t idx, const stratum::capnp::MiningJob::Reader& job);
    bool evaluateSwitchOnJob(size_t idx);
    void publishJob(size_t idx);
    void broadcastToUpstreamSessions(size_t idx, const std::vector<uint8_t>& payload);
    void broadcastToSessionIds(const std::vector<uint8_t>& payload,
                               const std::vector<uint32_t>& session_ids);

    // Downstream callbacks
    void onClientRegister(std::shared_ptr<ClientSession> session,
                          const stratum::capnp::RegisterRequest::Reader& req);
    std::vector<uint8_t> onClientGetJob(const ClientSession& session);
    void onClientDisconnect(uint32_t session_id);

    kj::Promise<StratumTcpServer::ShareResult> handleDownstreamShare(
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<ClientSession> session);
};

} // namespace stratum_local
