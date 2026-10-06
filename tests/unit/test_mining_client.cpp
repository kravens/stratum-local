#include "stratum-local/mining_client.h"
#include "stratum-local/common.h"

#include <capnp/ez-rpc.h>
#include <kj/async-io.h>
#include <cassert>
#include <iostream>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <signal.h>

namespace {

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"

class MockThreadServer final : public mp::Thread::Server {
public:
    explicit MockThreadServer(kj::StringPtr name) : m_name(kj::str(name)) {}
    kj::Promise<void> getName(GetNameContext context) override {
        capnp::MessageSize hint{1, 32};
        context.getResults(hint).setResult(m_name);
        return kj::READY_NOW;
    }
private:
    kj::String m_name;
};

class MockThreadMapServer final : public mp::ThreadMap::Server {
public:
    kj::Promise<void> makeThread(MakeThreadContext context) override {
        auto name = context.getParams().getName();
        capnp::MessageSize hint{1, 64};
        context.getResults(hint).setResult(mp::Thread::Client(kj::heap<MockThreadServer>(name)));
        return kj::READY_NOW;
    }
};

class MockBlockTemplateServer final : public ipc::capnp::messages::BlockTemplate::Server {
protected:
    kj::Promise<void> getBlockHeader(GetBlockHeaderContext context) override {
        uint8_t hdr[80] = {0};
        // version = 0x20000000
        hdr[3] = 0x20;
        // prevHash = 0xaa...
        std::memset(hdr + 4, 0xaa, 32);
        // ntime = 1700000000 = 0x6553f100
        hdr[68] = 0x00; hdr[69] = 0xf1; hdr[70] = 0x53; hdr[71] = 0x65;
        // nbits = 0x17058a97
        hdr[72] = 0x97; hdr[73] = 0x8a; hdr[74] = 0x05; hdr[75] = 0x17;

        context.getResults().setResult(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(hdr), 80));
        return kj::READY_NOW;
    }

    kj::Promise<void> getCoinbaseTx(GetCoinbaseTxContext context) override {
        auto results = context.getResults();
        auto cb = results.initResult();
        cb.setVersion(2);
        cb.setSequence(0xffffffff);

        auto bip34 = stratum_local::encode_bip34_height(840000);
        cb.setScriptSigPrefix(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(bip34.data()), bip34.size()));

        std::array<uint8_t, 32> witness_reserved{};
        cb.setWitness(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(witness_reserved.data()), witness_reserved.size()));

        cb.setBlockRewardRemaining(312500000LL);

        auto req_outs = cb.initRequiredOutputs(1);
        std::vector<uint8_t> segwit_out(38, 0x00); // 0 satoshis for SegWit commitment
        segwit_out[8] = 0x26; // script length 38
        segwit_out[9] = 0x6a; // OP_RETURN
        segwit_out[10] = 0x24; // OP_PUSHBYTES_36
        segwit_out[11] = 0xaa;
        segwit_out[12] = 0x21;
        segwit_out[13] = 0xa9;
        segwit_out[14] = 0xed;
        req_outs.set(0, kj::arrayPtr(reinterpret_cast<const capnp::byte*>(segwit_out.data()), segwit_out.size()));

        return kj::READY_NOW;
    }

    kj::Promise<void> getCoinbaseMerklePath(GetCoinbaseMerklePathContext context) override {
        auto results = context.getResults();
        auto list = results.initResult(2);
        std::array<uint8_t, 32> b1{1};
        std::array<uint8_t, 32> b2{2};
        list.set(0, kj::arrayPtr(reinterpret_cast<const capnp::byte*>(b1.data()), 32));
        list.set(1, kj::arrayPtr(reinterpret_cast<const capnp::byte*>(b2.data()), 32));
        return kj::READY_NOW;
    }

    kj::Promise<void> submitSolution(SubmitSolutionContext context) override {
        context.getResults().setResult(true);
        return kj::READY_NOW;
    }

    kj::Promise<void> waitNext(WaitNextContext context) override {
        context.getResults().setResult(thisCap());
        return kj::READY_NOW;
    }

    kj::Promise<void> interruptWait(InterruptWaitContext context) override {
        (void)context;
        return kj::READY_NOW;
    }
};

class MockMiningServer final : public ipc::capnp::messages::Mining::Server {
protected:
    kj::Promise<void> isInitialBlockDownload(IsInitialBlockDownloadContext context) override {
        context.getResults().setResult(false);
        return kj::READY_NOW;
    }

    kj::Promise<void> createNewBlock(CreateNewBlockContext context) override {
        context.getResults().setResult(kj::heap<MockBlockTemplateServer>());
        return kj::READY_NOW;
    }

    kj::Promise<void> checkBlock(CheckBlockContext context) override {
        context.getResults().setResult(true);
        return kj::READY_NOW;
    }
};

class MockInitServer final : public ipc::capnp::messages::Init::Server {
protected:
    kj::Promise<void> construct(ConstructContext context) override {
        (void)context;
        context.getResults().setThreadMap(mp::ThreadMap::Client(kj::heap<MockThreadMapServer>()));
        return kj::READY_NOW;
    }

    kj::Promise<void> makeMining(MakeMiningContext context) override {
        (void)context;
        context.getResults().setResult(ipc::capnp::messages::Mining::Client(kj::heap<MockMiningServer>()));
        return kj::READY_NOW;
    }
};

#pragma GCC diagnostic pop

} // anonymous namespace

void test_mining_client_ipc_flow() {
    std::cout << "[RUN] test_mining_client_ipc_flow..." << std::endl;

    std::string test_sock = "/tmp/test_mining_ipc_" + std::to_string(getpid()) + ".sock";
    ::unlink(test_sock.c_str());

    pid_t child_pid = fork();
    if (child_pid == 0) {
        // Child: Run mock Bitcoind IPC server
        capnp::EzRpcServer server(kj::heap<MockInitServer>(), "unix:" + test_sock);
        kj::NEVER_DONE.wait(server.getWaitScope());
        _exit(0);
    }

    // Parent: wait for server socket to bind
    for (int i = 0; i < 50; ++i) {
        struct stat st{};
        if (stat(test_sock.c_str(), &st) == 0) {
            break;
        }
        usleep(20000); // 20ms
    }

    // Verify client connection
    stratum_local::MiningClient client(test_sock);
    assert(!client.isConnected());

    bool connected = client.connect();
    assert(connected);
    assert(client.isConnected());
    std::cout << "  [PASS] EzRpcClient connected and exchanged ThreadMaps." << std::endl;

    // Verify IBD check
    assert(!client.isInitialBlockDownload());
    std::cout << "  [PASS] isInitialBlockDownload() reported false." << std::endl;

    // Verify createNewBlock template extraction
    auto job_opt = client.createNewBlock();
    assert(job_opt.has_value());
    const auto& job = *job_opt;

    assert(job.job_id == 1);
    assert(job.height == 840000);
    assert(job.version == 0x20000000);
    assert(job.block_reward_remaining == 312500000LL);
    assert(job.total_reward_sats == 312500000ULL);
    assert(job.required_outputs.size() == 1);
    assert(job.required_outputs[0].size() == 38);
    assert(job.merkle_path.size() == 2);
    std::cout << "  [PASS] createNewBlock() extracted structured MiningJobData." << std::endl;

    // Verify checkBlock (consensus pre-validation)
    std::vector<uint8_t> dummy_block(100, 0x42);
    auto check_res = client.checkBlock(dummy_block, false);
    assert(check_res.valid);
    std::cout << "  [PASS] checkBlock(checkPow = false) verified candidate block." << std::endl;

    // Verify submitSolution (auto-relay) with valid job_id
    std::vector<uint8_t> dummy_coinbase(50, 0x99);
    bool submit_res = client.submitSolution(job.job_id, job.version, job.ntime, 0x12345678, dummy_coinbase);
    assert(submit_res);
    std::cout << "  [PASS] submitSolution(job_id) returned success." << std::endl;

    // Verify submitSolution with non-existent job_id fails safely
    bool invalid_res = client.submitSolution(999999, job.version, job.ntime, 0x12345678, dummy_coinbase);
    assert(!invalid_res);
    std::cout << "  [PASS] submitSolution with unknown job_id rejected cleanly." << std::endl;

    // Verify retainTemplates
    client.retainTemplates({job.job_id});
    assert(client.submitSolution(job.job_id, job.version, job.ntime, 0x12345678, dummy_coinbase));
    std::cout << "  [PASS] retainTemplates preserved valid template capability." << std::endl;

    client.disconnect();
    assert(!client.isConnected());
    std::cout << "  [PASS] Disconnected cleanly." << std::endl;

    ::kill(child_pid, SIGTERM);
    ::waitpid(child_pid, nullptr, 0);
    ::unlink(test_sock.c_str());
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << " Stratum-Local Phase 4 IPC Unit Tests   " << std::endl;
    std::cout << "========================================" << std::endl;

    test_mining_client_ipc_flow();

    std::cout << "All Stratum-Local Phase 4 tests passed successfully!" << std::endl;
    return 0;
}
