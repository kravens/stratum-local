#pragma once

#include "stratum-local/common.h"
#include "proto/bitcoin/mining.capnp.h"
#include "proto/bitcoin/init.capnp.h"
#include "proto/mp/proxy.capnp.h"

#include <capnp/ez-rpc.h>
#include <kj/async-io.h>

#include <string>
#include <vector>
#include <array>
#include <memory>
#include <atomic>
#include <optional>
#include <chrono>
#include <map>
#include <unordered_set>

namespace stratum_local {

struct MiningJobData {
    uint32_t job_id{0};
    uint32_t version_rolling_mask{0x1fffe000};
    uint32_t job_prefix{0};
    std::chrono::steady_clock::time_point created_at{std::chrono::steady_clock::now()};
    uint32_t coinbase_version{2};
    uint32_t coinbase_sequence{0xFFFFFFFF};
    uint32_t coinbase_lock_time{0};
    uint32_t version{0};
    std::array<uint8_t, 32> prev_hash{};
    uint32_t nbits{0};
    uint32_t ntime{0};
    uint32_t height{0};
    uint16_t tx_count{1};
    uint64_t fees_sats{0};
    int64_t block_reward_remaining{0};
    uint64_t total_reward_sats{0};
    uint64_t total_sats{0};
    uint64_t unallocated_sats{0};
    std::vector<uint8_t> script_sig_head;
    std::vector<uint8_t> script_sig_tail;
    std::vector<uint8_t> witness_reserved;
    std::vector<uint8_t> template_vouts;
    uint16_t template_vout_count{0};
    std::vector<std::array<uint8_t, 32>> merkle_path;
    uint8_t graffiti_budget{32};

    // Consensus pre-validation template block data
    std::vector<uint8_t> raw_template_block;
    size_t vtx1_offset{0};
    uint64_t total_tx_count{1};
    uint32_t max_coinbase_weight{8000};
    uint32_t coinbase_weight_budget{0};
};

struct CheckBlockResult {
    bool valid{false};
    std::string reason;
    std::string debug;
};

class MiningClient {
public:
    explicit MiningClient(std::string socket_path = "/run/bitcoind/mining.sock");
    virtual ~MiningClient();

    // Transport and handshake management
    bool connect();
    void disconnect();
    bool isConnected() const;

    // Node state inquiry
    bool isInitialBlockDownload();

    // Template generation and streaming
    std::optional<MiningJobData> createNewBlock();
    std::optional<MiningJobData> waitNext(double timeout_seconds = 25.0, int64_t fee_threshold = 50000);
    void interruptWait();

    // Solution verification and submission
    CheckBlockResult checkBlock(const std::vector<uint8_t>& raw_block, bool check_pow = false);
    bool submitSolution(uint32_t job_id, uint32_t version, uint32_t timestamp, uint32_t nonce, const std::vector<uint8_t>& coinbase_tx);
    void retainTemplates(const std::unordered_set<uint32_t>& keep_job_ids);

    void setBlockReservedWeight(uint32_t weight) { m_block_reserved_weight = weight; }
    uint32_t getBlockReservedWeight() const { return m_block_reserved_weight; }

private:
    std::string m_socket_path;
    uint32_t m_block_reserved_weight{8000};
    std::atomic<bool> m_connected{false};
    std::atomic<bool> m_have_mining{false};
    std::atomic<bool> m_has_template{false};
    std::atomic<bool> m_was_reconnected{false};
    std::atomic<uint32_t> m_next_job_id{1};

    std::unique_ptr<capnp::EzRpcClient> m_rpc_client;
    mp::ThreadMap::Client m_our_threadmap{nullptr};
    mp::ThreadMap::Client m_server_threadmap{nullptr};
    mp::Thread::Client m_callback_thread{nullptr};
    mp::Thread::Client m_exec_thread{nullptr};

    ipc::capnp::messages::Mining::Client m_mining{nullptr};
    std::map<uint32_t, ipc::capnp::messages::BlockTemplate::Client> m_templates;
    uint32_t m_latest_job_id{0};

    template <typename CtxBuilder>
    void fillContext(CtxBuilder ctx) {
        ctx.setThread(m_exec_thread);
        ctx.setCallbackThread(m_callback_thread);
    }

    bool obtainMining();
    MiningJobData extractJobData(ipc::capnp::messages::BlockTemplate::Client& block_template, uint32_t job_id);
};

} // namespace stratum_local
