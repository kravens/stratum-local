#include "stratum-ws/mining_client.h"

#include <kj/debug.h>
#include <sys/stat.h>
#include <cstring>
#include <iostream>

namespace stratum_ws {

namespace {

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
class ThreadServer final : public mp::Thread::Server {
public:
    explicit ThreadServer(kj::StringPtr name) : m_name(kj::str(name)) {}

    kj::Promise<void> getName(GetNameContext context) override {
        capnp::MessageSize hint{1, 32};
        context.getResults(hint).setResult(m_name);
        return kj::READY_NOW;
    }
private:
    kj::String m_name;
};

class ThreadMapServer final : public mp::ThreadMap::Server {
public:
    kj::Promise<void> makeThread(MakeThreadContext context) override {
        auto name = context.getParams().getName();
        capnp::MessageSize hint{1, 64};
        context.getResults(hint).setResult(mp::Thread::Client(kj::heap<ThreadServer>(name)));
        return kj::READY_NOW;
    }
};
#pragma GCC diagnostic pop

bool isSocketReady(const std::string& socket_path) {
    struct stat st{};
    return (stat(socket_path.c_str(), &st) == 0);
}

uint32_t readU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
          (static_cast<uint32_t>(p[1]) << 8) |
          (static_cast<uint32_t>(p[2]) << 16) |
          (static_cast<uint32_t>(p[3]) << 24);
}

} // anonymous namespace

MiningClient::MiningClient(std::string socket_path)
    : m_socket_path(std::move(socket_path)) {}

MiningClient::~MiningClient() {
    disconnect();
}

bool MiningClient::connect() {
    if (m_connected.load()) {
        return true;
    }

    if (!isSocketReady(m_socket_path)) {
        return false;
    }

    try {
        m_rpc_client = std::make_unique<capnp::EzRpcClient>("unix:" + m_socket_path);
        auto& ws = m_rpc_client->getWaitScope();
        auto init = m_rpc_client->getMain<ipc::capnp::messages::Init>();

        // 1. Set up callback thread map
        m_our_threadmap = mp::ThreadMap::Client(kj::heap<ThreadMapServer>());
        {
            auto mk = m_our_threadmap.makeThreadRequest();
            mk.setName("stratum-wsd-callback");
            m_callback_thread = mk.send().wait(ws).getResult();
        }

        // 2. Exchange thread maps with bitcoind
        {
            auto req = init.constructRequest();
            req.setThreadMap(m_our_threadmap);
            m_server_threadmap = req.send().wait(ws).getThreadMap();
        }
        {
            auto mk = m_server_threadmap.makeThreadRequest();
            mk.setName("bitcoin-execution");
            m_exec_thread = mk.send().wait(ws).getResult();
        }

        m_connected.store(true);
    } catch (const kj::Exception&) {
        disconnect();
        return false;
    }

    return obtainMining();
}

void MiningClient::disconnect() {
    m_connected.store(false);
    m_have_mining.store(false);
    m_has_template.store(false);
    m_current_template = nullptr;
    m_mining = nullptr;
    m_exec_thread = nullptr;
    m_callback_thread = nullptr;
    m_server_threadmap = nullptr;
    m_our_threadmap = nullptr;
    m_rpc_client.reset();
}

bool MiningClient::isConnected() const {
    return m_connected.load() && m_have_mining.load();
}

bool MiningClient::obtainMining() {
    if (!m_rpc_client || !m_connected.load()) {
        return false;
    }

    try {
        auto& ws = m_rpc_client->getWaitScope();
        auto init = m_rpc_client->getMain<ipc::capnp::messages::Init>();

        auto req = init.makeMiningRequest();
        fillContext(req.initContext());
        m_mining = req.send().wait(ws).getResult();

        // Probe capability to verify it is responsive
        auto probe = m_mining.isInitialBlockDownloadRequest();
        fillContext(probe.initContext());
        probe.send().wait(ws);

        m_have_mining.store(true);
        return true;
    } catch (const kj::Exception&) {
        m_have_mining.store(false);
        return false;
    }
}

bool MiningClient::isInitialBlockDownload() {
    if (!isConnected()) {
        return true;
    }

    try {
        auto& ws = m_rpc_client->getWaitScope();
        auto req = m_mining.isInitialBlockDownloadRequest();
        fillContext(req.initContext());
        return req.send().wait(ws).getResult();
    } catch (const kj::Exception&) {
        disconnect();
        return true;
    }
}

std::optional<MiningJobData> MiningClient::createNewBlock() {
    if (!isConnected()) {
        if (!connect()) return std::nullopt;
    }

    try {
        auto& ws = m_rpc_client->getWaitScope();
        auto req = m_mining.createNewBlockRequest();
        fillContext(req.initContext());

        auto opts = req.initOptions();
        opts.setUseMempool(true);

        auto resp = req.send().wait(ws);
        m_current_template = resp.getResult();
        m_has_template.store(true);

        uint64_t job_id = m_next_job_id.fetch_add(1);
        return extractJobData(m_current_template, job_id);
    } catch (const kj::Exception&) {
        disconnect();
        return std::nullopt;
    }
}

std::optional<MiningJobData> MiningClient::waitNext(double timeout_seconds) {
    if (!m_has_template.load()) {
        return createNewBlock();
    }

    try {
        auto& ws = m_rpc_client->getWaitScope();
        auto req = m_current_template.waitNextRequest();
        fillContext(req.initContext());

        auto opts = req.initOptions();
        opts.setTimeout(timeout_seconds * 1000.0);

        auto resp = req.send().wait(ws);
        if (!resp.hasResult()) {
            return std::nullopt;
        }
        m_current_template = resp.getResult();
        m_has_template.store(true);

        uint64_t job_id = m_next_job_id.fetch_add(1);
        return extractJobData(m_current_template, job_id);
    } catch (const kj::Exception& e) {
        std::cerr << "[IPC ERROR] waitNext: " << e.getDescription().cStr() << std::endl;
        disconnect();
        return std::nullopt;
    }
}

void MiningClient::interruptWait() {
    if (!m_has_template.load()) {
        return;
    }

    try {
        auto req = m_current_template.interruptWaitRequest();
        // interruptWait is non-blocking / void without context
        auto promise = req.send();
        (void)promise;
    } catch (const kj::Exception&) {
        // Stale template cancellation failure is non-fatal
    }
}

bool MiningClient::checkBlock(const std::vector<uint8_t>& raw_block, bool check_pow) {
    if (!isConnected()) {
        return false;
    }

    try {
        auto& ws = m_rpc_client->getWaitScope();
        auto req = m_mining.checkBlockRequest();
        fillContext(req.initContext());

        req.setBlock(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(raw_block.data()), raw_block.size()));
        auto opts = req.initOptions();
        opts.setCheckMerkleRoot(true);
        opts.setCheckPow(check_pow);

        auto resp = req.send().wait(ws);
        return resp.getResult();
    } catch (const kj::Exception&) {
        return false;
    }
}

bool MiningClient::submitSolution(uint32_t version, uint32_t timestamp, uint32_t nonce, const std::vector<uint8_t>& coinbase_tx) {
    if (!m_has_template.load()) {
        return false;
    }

    try {
        auto& ws = m_rpc_client->getWaitScope();
        auto req = m_current_template.submitSolutionRequest();
        fillContext(req.initContext());

        req.setVersion(version);
        req.setTimestamp(timestamp);
        req.setNonce(nonce);
        req.setCoinbase(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(coinbase_tx.data()), coinbase_tx.size()));

        auto resp = req.send().wait(ws);
        return resp.getResult();
    } catch (const kj::Exception&) {
        return false;
    }
}

MiningJobData MiningClient::extractJobData(ipc::capnp::messages::BlockTemplate::Client& block_template, uint64_t job_id) {
    auto& ws = m_rpc_client->getWaitScope();

    MiningJobData job;
    job.job_id = job_id;
    job.clean_jobs = true;

    // 1. Extract block header parameters (80 bytes)
    {
        auto req = block_template.getBlockHeaderRequest();
        fillContext(req.initContext());
        auto resp = req.send().wait(ws);
        auto hdr_data = resp.getResult();

        if (hdr_data.size() >= 80) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(hdr_data.begin());
            job.version = readU32LE(p + 0);
            std::memcpy(job.prev_hash.data(), p + 4, 32);
            // p + 36 is merkle root (computed downstream by miner)
            job.min_ntime = readU32LE(p + 68);
            job.nbits = readU32LE(p + 72);
        }
    }

    // 2. Extract structured CoinbaseTx (PR #33819 / early 2026 schema)
    {
        auto req = block_template.getCoinbaseTxRequest();
        fillContext(req.initContext());
        auto resp = req.send().wait(ws);
        auto cb = resp.getResult();

        auto script_sig = cb.getScriptSigPrefix();
        job.script_sig_prefix.assign(script_sig.begin(), script_sig.end());

        auto witness = cb.getWitness();
        job.witness_reserved.assign(witness.begin(), witness.end());

        job.block_reward_remaining = cb.getBlockRewardRemaining();

        for (auto out : cb.getRequiredOutputs()) {
            job.required_outputs.emplace_back(out.begin(), out.end());
        }

        // Decode BIP 34 height from scriptSigPrefix
        if (!job.script_sig_prefix.empty()) {
            size_t len = job.script_sig_prefix[0];
            if (len >= 1 && len <= 4 && job.script_sig_prefix.size() >= 1 + len) {
                uint32_t h = 0;
                for (size_t i = 0; i < len; ++i) {
                    h |= static_cast<uint32_t>(job.script_sig_prefix[1 + i]) << (8 * i);
                }
                job.height = h;
            }
        }
    }

    // 3. Extract Merkle Path
    {
        auto req = block_template.getCoinbaseMerklePathRequest();
        fillContext(req.initContext());
        auto resp = req.send().wait(ws);

        for (auto branch : resp.getResult()) {
            if (branch.size() == 32) {
                std::array<uint8_t, 32> h{};
                std::memcpy(h.data(), branch.begin(), 32);
                job.merkle_path.push_back(h);
            }
        }
    }

    return job;
}

} // namespace stratum_ws
