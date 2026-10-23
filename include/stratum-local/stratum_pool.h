#pragma once

#include "stratum-local/endpoint.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/job.h"
#include "stratum-local/prefix_slicer.h"
#include "stratum-local/pplns_ledger.h"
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

namespace stratum_local {

struct PoolConfig {
    Endpoint upstream_endpoint{Endpoint::parse("tcp://127.0.0.1:3332")};
    Endpoint listen_endpoint{Endpoint::parse("tcp://0.0.0.0:3333")};
    PplnsConfig pplns;
    VardiffConfig vardiff;
    uint32_t inactivity_timeout_seconds{180};
    uint64_t nominal_hashrate{1000000000000ULL}; // 1 TH/s default nominal pool hashrate
    std::string user_agent{"stratum-pool/0.1.0"};
    double vardiff_min_diff{1.0};
    std::string config_file_path;
    LogLevel log_level{LogLevel::INFO};
};

class StratumPool : public kj::AsyncObject {
public:
    StratumPool(kj::AsyncIoContext& context, PoolConfig config);
    ~StratumPool();

    kj::Promise<void> start();
    void stop();

    bool isUpstreamConnected() const { return m_upstream_connected.load(); }
    uint64_t rejectedUpstreamJobs() const { return m_rejected_upstream_jobs.load(); }
    const PplnsLedger& ledger() const { return m_ledger; }
    PplnsLedger& ledger() { return m_ledger; }

private:
    kj::AsyncIoContext& m_context;
    PoolConfig m_config;
    std::atomic<bool> m_running{true};

    // PPLNS Reward Engine
    PplnsLedger m_ledger;

    // Upstream Bitcoin node / template provider connection
    std::atomic<bool> m_upstream_connected{false};
    kj::Own<kj::AsyncIoStream> m_upstream_stream;
    uint8_t m_len_buf[4]{};
    uint32_t m_upstream_worker_prefix{0};

    // Upstream raw template & synthesized pool vouts
    std::mutex m_template_mutex;
    uint32_t m_current_upstream_job_id{0};
    std::vector<uint8_t> m_current_base_vouts;
    uint16_t m_current_base_vout_count{0};
    std::vector<uint8_t> m_current_pool_vouts;
    uint16_t m_current_pool_vout_count{0};
    MiningJobData m_current_job_data;
    bool m_has_current_job{false};
    uint64_t m_current_total_sats{0};
    uint64_t m_current_unallocated_sats{0};
    std::atomic<uint64_t> m_rejected_upstream_jobs{0};
    std::atomic<uint8_t> m_next_upstream_share_id{1};
    std::vector<uint8_t> m_latest_broadcast_job;

    // Target tracking (upstream SetTarget vs block nbits network target)
    std::array<uint8_t, 32> m_upstream_target{target_from_difficulty(1.0)};
    std::array<uint8_t, 32> m_network_target{target_from_difficulty(1.0)};
    std::mutex m_target_mutex;

    // Downstream miner server
    std::unique_ptr<StratumTcpServer> m_downstream_server;
    kj::Own<kj::ConnectionReceiver> m_downstream_receiver;

    // Session allocations: session_id -> SubAllocation
    std::mutex m_alloc_mutex;
    std::unordered_map<uint32_t, SubAllocation> m_session_allocations;

    // Upstream methods
    kj::Promise<void> connectUpstream();
    kj::Promise<void> upstreamReadLoop();
    void handleUpstreamMessage(capnp::FlatArrayMessageReader& reader);

    // Dynamic Job synthesis
    void synthesizeAndBroadcastJob(const stratum::capnp::MiningJob::Reader& base_job);

    // Downstream listener & dispatch
    kj::Promise<void> listenDownstream();
    kj::Promise<void> acceptLoop(kj::ConnectionReceiver& receiver);

    // Downstream event hooks
    void onClientRegister(std::shared_ptr<ClientSession> session, const stratum::capnp::RegisterRequest::Reader& req);
    std::vector<uint8_t> onClientGetJob(const ClientSession& session);
    void onClientDisconnect(uint32_t session_id);

    // Share submission callback
    kj::Promise<StratumTcpServer::ShareResult> handleDownstreamShare(
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<ClientSession> session);
};

} // namespace stratum_local
