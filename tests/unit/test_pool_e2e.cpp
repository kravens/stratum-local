#include "stratum-local/stratum_pool.h"
#include "stratum-local/tcp_server.h"
#include "proto/stratum.capnp.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/async-io.h>
#include <arpa/inet.h>

#include <iostream>
#include <cassert>
#include <cstring>
#include <vector>

namespace {

kj::Promise<void> readExact(kj::AsyncInputStream& stream, uint8_t* buffer, size_t remaining) {
    return stream.read(buffer, 1, remaining).then([&stream, buffer, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Stream disconnected unexpectedly");
        }
        if (amount >= remaining) {
            return kj::READY_NOW;
        }
        return readExact(stream, buffer + amount, remaining - amount);
    });
}

kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, capnp::MessageBuilder& msg) {
    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    uint32_t len = static_cast<uint32_t>(bytes.size());
    uint32_t len_be = htonl(len);

    auto buffer = kj::heapArray<uint8_t>(4 + len);
    std::memcpy(buffer.begin(), &len_be, 4);
    std::memcpy(buffer.begin() + 4, bytes.begin(), len);

    auto slice = buffer.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

kj::Promise<kj::Array<capnp::word>> readFrame(kj::AsyncInputStream& stream) {
    auto len_buf = kj::heapArray<uint8_t>(4);
    auto len_ptr = len_buf.begin();
    return readExact(stream, len_ptr, 4).then([&stream, len_buf = kj::mv(len_buf)]() mutable -> kj::Promise<kj::Array<capnp::word>> {
        uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(len_buf.begin()));
        if (length == 0 || length > 16 * 1024 * 1024 || length % sizeof(capnp::word) != 0) {
            return KJ_EXCEPTION(FAILED, "Invalid frame length");
        }
        size_t word_count = length / sizeof(capnp::word);
        auto words = kj::heapArray<capnp::word>(word_count);
        auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());
        return readExact(stream, bytes_ptr, length).then([words = kj::mv(words)]() mutable {
            return kj::mv(words);
        });
    });
}

std::vector<uint8_t> make_node_template_bytes(uint32_t job_id, uint64_t total_sats) {
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto job = root.initMiningJob();

    job.setJobId(job_id);
    job.setHeight(840002);
    job.setVersion(0x20000000);
    std::array<uint8_t, 32> prevhash{};
    prevhash.fill(0x33);
    job.setPrevHash(capnp::Data::Reader(prevhash.data(), 32));
    job.setNbits(0x1d00ffff);
    job.setNtime(1700000000);
    job.setTotalSats(total_sats);
    job.setCoinbaseVersion(2);
    job.setCoinbaseSequence(0xfffffffe);
    job.setCoinbaseLockTime(840001);

    // SegWit commitment output in templateVouts
    std::vector<uint8_t> segwit_script = { 0x6a, 0x24, 0xaa, 0x21, 0xa9, 0xed };
    segwit_script.resize(38, 0xaa);
    uint8_t txout_buf[128];
    size_t txout_len = build_coinbase_output(txout_buf, sizeof(txout_buf), 0, segwit_script.data(), segwit_script.size());
    job.setTemplateVouts(capnp::Data::Reader(txout_buf, txout_len));
    job.setTemplateVoutCount(1);
    job.setUnallocatedSats(total_sats);

    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    return std::vector<uint8_t>(bytes.begin(), bytes.end());
}

} // anonymous namespace

void test_pool_pplns_onchain_payouts_e2e() {
    std::cout << "[RUN] test_pool_pplns_onchain_payouts_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t node_port = 29790;
    const uint16_t pool_port = 29791;

    // 1. Mock Bitcoin Core Node upstream
    stratum_local::StratumTcpServer node_server(node_port);
    node_server.setCurrentJob(make_node_template_bytes(1, 312500000ULL)); // 3.125 BTC
    auto node_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", node_port).wait(waitScope);
    auto node_rx = node_addr->listen();

    struct Loop {
        static kj::Promise<void> loop(stratum_local::StratumTcpServer& s, kj::ConnectionReceiver& r) {
            return r.accept().then([&s, &r](kj::Own<kj::AsyncIoStream> stream) {
                s.acceptSession(kj::mv(stream)).detach([](kj::Exception&&) {});
                return loop(s, r);
            });
        }
    };
    Loop::loop(node_server, *node_rx).detach([](kj::Exception&&) {});

    // 2. Start StratumPool with PPLNS configuration
    stratum_local::PoolConfig pool_cfg;
    pool_cfg.upstream_endpoint = stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(node_port));
    pool_cfg.listen_endpoint = stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(pool_port));
    pool_cfg.pplns.pool_fee_percent = 1.0; // 1% pool fee
    pool_cfg.pplns.pool_fee_address = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa"; // Pool treasury
    pool_cfg.pplns.window_total_difficulty = 1000000.0;

    auto pool = std::make_unique<stratum_local::StratumPool>(io_context, pool_cfg);
    pool->start().detach([](kj::Exception&&) {});

    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);
    assert(pool->isUpstreamConnected());

    auto client_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", pool_port).wait(waitScope);

    // 3. Connect Miner Alice (Bech32 address)
    const std::string alice_addr = "bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4";
    auto alice_miner = client_addr->connect().wait(waitScope);
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity(alice_addr + ".rig1");
        req.setNominalHashRate(500000000000ULL);
        writeFrame(*alice_miner, reg_msg).wait(waitScope);
    }
    readFrame(*alice_miner).wait(waitScope); // RegResp
    readFrame(*alice_miner).wait(waitScope); // SetTarget
    readFrame(*alice_miner).wait(waitScope); // Job 1

    // 4. Connect Miner Bob (Base58 address)
    const std::string bob_addr = "1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa";
    auto bob_miner = client_addr->connect().wait(waitScope);
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity(bob_addr + ".rig2");
        req.setNominalHashRate(500000000000ULL);
        writeFrame(*bob_miner, reg_msg).wait(waitScope);
    }
    readFrame(*bob_miner).wait(waitScope); // RegResp
    readFrame(*bob_miner).wait(waitScope); // SetTarget
    readFrame(*bob_miner).wait(waitScope); // Job 1

    // 5. Alice submits 1 share, Bob submits 3 shares
    // (PPLNS score: Alice = 25%, Bob = 75%)
    {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(1);
        sub.setJobId(1);
        writeFrame(*alice_miner, sub_msg).wait(waitScope);

        auto words = readFrame(*alice_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        assert(reader.getRoot<stratum::capnp::StratumMessage>().getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
    }
    for (int i = 0; i < 3; ++i) {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(static_cast<uint8_t>(2 + i));
        sub.setJobId(1);
        writeFrame(*bob_miner, sub_msg).wait(waitScope);

        auto words = readFrame(*bob_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        assert(reader.getRoot<stratum::capnp::StratumMessage>().getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
    }

    assert(pool->ledger().shareCount() == 4);
    assert(pool->ledger().activeContributorCount() == 2);
    std::cout << "  [PASS] Shares successfully recorded in pool PPLNS ledger!" << std::endl;

    // 6. Upstream Bitcoin Node delivers new block template (Job 2)
    auto job2_bytes = make_node_template_bytes(2, 312500000ULL);
    node_server.queueBroadcast(job2_bytes);
    node_server.processPendingBroadcasts();

    // 7. Verify Alice receives synthesized Job 2 with on-chain payouts
    {
        auto words = readFrame(*alice_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        auto job = msg.getMiningJob();
        assert(job.getJobId() == 2);
        assert(job.getUnallocatedSats() == 0); // Server fully manages coinbase payouts on-chain
        assert(job.getTemplateVoutCount() >= 3); // SegWit commitment + Alice + Bob + Pool fee
        std::cout << "  [PASS] Miner received synthesized PPLNS block template with "
                  << job.getTemplateVoutCount() << " on-chain coinbase outputs!" << std::endl;
    }

    // 8. Verify Bob also receives Job 2
    {
        auto words = readFrame(*bob_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        assert(msg.getMiningJob().getJobId() == 2);
    }

    pool->stop();
    std::cout << "  [PASS] Micro-pool PPLNS end-to-end test passed successfully!" << std::endl;
}

int main() {
    test_pool_pplns_onchain_payouts_e2e();
    std::cout << "\n>>> ALL STRATUM POOL TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
