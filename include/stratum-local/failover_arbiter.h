#pragma once

#include "stratum-local/endpoint.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/prefix_slicer.h"
#include "stratum-local/vardiff.h"
#include "stratum-local/logging.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>
#include <arpa/inet.h>

#include <vector>
#include <string>
#include <memory>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <chrono>

#include "stratum-local/config.h"

namespace stratum_local {

class FailoverArbiter : public kj::AsyncObject {
public:
    FailoverArbiter(kj::AsyncIoContext& context, FailoverConfig config);
    ~FailoverArbiter();

    kj::Promise<void> start();
    void stop();

    size_t activeUpstreamIndex() const { return m_active_upstream_idx.load(); }
    bool isUpstreamConnected(size_t idx) const;

private:
    struct UpstreamState {
        size_t index{0};
        Endpoint endpoint;
        kj::Own<kj::AsyncIoStream> stream;
        bool connected{false};
        uint8_t len_buf[4]{};

        std::string server_identity;
        std::string server_agent;

        std::string name() const {
            if (!server_identity.empty()) {
                return "Upstream[" + std::to_string(index) + "] (" + server_identity + ")";
            }
            return "Upstream[" + std::to_string(index) + "]";
        }

        std::vector<uint8_t> extranonce1;
        std::array<uint8_t, 32> upstream_target{};
        bool has_upstream_target{false};

        std::array<uint8_t, 32> last_prev_hash{};
        uint32_t last_height{0};
        uint64_t last_reward_sats{0};
        uint32_t last_real_job_id{0};

        struct CachedJob {
            uint32_t job_id{0};
            uint32_t version_rolling_mask{0};
            uint32_t coinbase_version{2};
            std::vector<uint8_t> script_sig_head;
            std::vector<uint8_t> script_sig_tail;
            std::vector<uint8_t> template_graffiti;
            uint32_t coinbase_sequence{0xfffffffe};
            std::vector<uint8_t> template_vouts;
            uint32_t coinbase_lock_time{0};
            std::vector<uint8_t> merkle_path;
            uint32_t version{0};
            std::array<uint8_t, 32> prev_hash{};
            uint32_t ntime{0};
            uint32_t nbits{0};
            uint32_t height{0};
            uint64_t total_sats{0};
            uint64_t unallocated_sats{0};
            uint16_t tx_count{0};
            uint32_t coinbase_weight_budget{0};
            uint16_t template_vout_count{0};
            uint8_t graffiti_budget{0};
            uint8_t script_sig_len{0};
        };
        bool has_job{false};
        CachedJob cached_job;
    };

    struct VirtualJobMapping {
        size_t upstream_idx{0};
        uint32_t real_job_id{0};
    };

    struct PendingShareReq {
        uint8_t downstream_share_id{0};
        uint32_t session_id{0};
        kj::Own<kj::PromiseFulfiller<StratumTcpServer::ShareResult>> fulfiller;
    };

    kj::AsyncIoContext& m_context;
    FailoverConfig m_config;
    std::atomic<bool> m_running{true};

    // Upstream connection states
    std::vector<std::unique_ptr<UpstreamState>> m_upstreams;
    std::atomic<size_t> m_active_upstream_idx{0};
    std::array<uint8_t, 32> m_active_prev_hash{};
    uint64_t m_active_reward_sats{0};

    // Virtual Job mapping: virtual_job_id -> VirtualJobMapping
    std::mutex m_job_map_mutex;
    uint32_t m_next_virtual_job_id{1};
    std::unordered_map<uint32_t, VirtualJobMapping> m_virtual_jobs;

    // Pending shares per upstream: (upstream_idx, upstream_share_id) -> PendingShareReq
    std::mutex m_pending_shares_mutex;
    uint8_t m_next_upstream_share_id{1};
    std::unordered_map<uint16_t, PendingShareReq> m_pending_shares; // key: (upstream_idx << 8) | share_id

    // Downstream server
    std::unique_ptr<StratumTcpServer> m_downstream_server;
    kj::Own<kj::ConnectionReceiver> m_downstream_receiver;

    // Upstream methods
    kj::Promise<void> connectUpstream(size_t idx);
    kj::Promise<void> upstreamReadLoop(size_t idx);
    void handleUpstreamMessage(size_t idx, const stratum::capnp::StratumMessage::Reader& msg);

    // Downstream listener & dispatch
    kj::Promise<void> listenDownstream();
    kj::Promise<void> acceptLoop(kj::ConnectionReceiver& receiver);

    // Share submission callback from downstream miners
    kj::Promise<StratumTcpServer::ShareResult> handleDownstreamShare(
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<ClientSession> session);

    // Arbitration evaluation
    void evaluateSwitchOnJob(size_t idx, const stratum::capnp::MiningJob::Reader& job);
    void evaluateFailoverOnDisconnect(size_t failed_idx);
    void broadcastJob(size_t idx, const UpstreamState::CachedJob& job);
};

} // namespace stratum_local
