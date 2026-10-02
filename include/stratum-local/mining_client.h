#pragma once

#include "stratum-ws/common.h"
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

namespace stratum_ws {

struct MiningJobData {
    uint64_t job_id{0};
    bool clean_jobs{true};
    uint32_t version{0};
    std::array<uint8_t, 32> prev_hash{};
    uint32_t nbits{0};
    uint32_t min_ntime{0};
    uint32_t height{0};
    int64_t block_reward_remaining{0};
    std::vector<uint8_t> script_sig_prefix;
    std::vector<uint8_t> witness_reserved;
    std::vector<std::vector<uint8_t>> required_outputs;
    std::vector<std::array<uint8_t, 32>> merkle_path;

    // Consensus pre-validation template block data
    std::vector<uint8_t> raw_template_block;
    size_t vtx1_offset{0};
    uint64_t total_tx_count{1};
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
    bool submitSolution(uint32_t version, uint32_t timestamp, uint32_t nonce, const std::vector<uint8_t>& coinbase_tx);


private:
    std::string m_socket_path;
    std::atomic<bool> m_connected{false};
    std::atomic<bool> m_have_mining{false};
    std::atomic<bool> m_has_template{false};
    std::atomic<uint64_t> m_next_job_id{1};

    std::unique_ptr<capnp::EzRpcClient> m_rpc_client;
    mp::ThreadMap::Client m_our_threadmap{nullptr};
    mp::ThreadMap::Client m_server_threadmap{nullptr};
    mp::Thread::Client m_callback_thread{nullptr};
    mp::Thread::Client m_exec_thread{nullptr};

    ipc::capnp::messages::Mining::Client m_mining{nullptr};
    ipc::capnp::messages::BlockTemplate::Client m_current_template{nullptr};

    template <typename CtxBuilder>
    void fillContext(CtxBuilder ctx) {
        ctx.setThread(m_exec_thread);
        ctx.setCallbackThread(m_callback_thread);
    }

    bool obtainMining();
    MiningJobData extractJobData(ipc::capnp::messages::BlockTemplate::Client& block_template, uint64_t job_id);
};

} // namespace stratum_ws

namespace stratum_local {
    using stratum_ws::MiningClient;
    using stratum_ws::MiningJobData;
    using stratum_ws::CheckBlockResult;
}
