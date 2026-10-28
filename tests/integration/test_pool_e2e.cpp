#include "stratum-local/stratum_pool.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/common.h"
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
        if (length == 0 || length > 16 * 1024 || length % sizeof(capnp::word) != 0) {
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

std::vector<uint8_t> make_node_template_bytes(uint32_t job_id, uint64_t total_sats, uint64_t upstream_fee_sats = 0) {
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
    job.setTxCount(1);

    auto head = stratum_local::encode_bip34_height(840002);
    head.push_back(0x42);
    job.setScriptSigHead(capnp::Data::Reader(head.data(), head.size()));

    std::vector<uint8_t> vouts_bytes;
    uint16_t vout_count = 0;

    if (upstream_fee_sats > 0) {
        // Upstream node operator fee output (P2WPKH)
        std::vector<uint8_t> fee_spk(22, 0x11);
        fee_spk[0] = 0x00;
        fee_spk[1] = 0x14;
        uint8_t fee_buf[64];
        size_t fee_len = build_coinbase_output(fee_buf, sizeof(fee_buf), upstream_fee_sats, fee_spk.data(), fee_spk.size());
        vouts_bytes.insert(vouts_bytes.end(), fee_buf, fee_buf + fee_len);
        vout_count++;
    }

    // SegWit commitment output in templateVouts
    std::vector<uint8_t> segwit_script = { 0x6a, 0x24, 0xaa, 0x21, 0xa9, 0xed };
    segwit_script.resize(38, 0xaa);
    uint8_t txout_buf[128];
    size_t txout_len = build_coinbase_output(txout_buf, sizeof(txout_buf), 0, segwit_script.data(), segwit_script.size());
    vouts_bytes.insert(vouts_bytes.end(), txout_buf, txout_buf + txout_len);
    vout_count++;

    job.setTemplateVouts(capnp::Data::Reader(vouts_bytes.data(), vouts_bytes.size()));
    job.setTemplateVoutCount(vout_count);
    job.setUnallocatedSats(total_sats > upstream_fee_sats ? (total_sats - upstream_fee_sats) : 0);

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
    std::array<uint8_t, 32> easy_target;
    easy_target.fill(0xff);
    node_server.setNetworkTarget(easy_target);
    stratum_local::VardiffConfig easy_vcfg;
    easy_vcfg.min_difficulty = 1e-12;
    easy_vcfg.initial_difficulty = 1e-12;
    easy_vcfg.target_share_interval_s = 0.0;
    easy_vcfg.min_shares_for_retarget = 100;
    node_server.setVardiffEngine(std::make_shared<stratum_local::VardiffEngine>(easy_vcfg));
    node_server.setCurrentJob(make_node_template_bytes(1, 312500000ULL)); // 3.125 BTC
    bool upstream_share_received = false;
    uint16_t upstream_received_vout_count = 0;
    std::vector<uint8_t> upstream_received_extranonce;
    node_server.setShareCallback([&](
        const stratum::capnp::SubmitShare::Reader& up_share,
        std::shared_ptr<stratum_local::ClientSession>) -> stratum_local::StratumTcpServer::ShareResult {
        if (up_share.getJobId() == 2) {
            upstream_share_received = true;
            upstream_received_vout_count = up_share.getMinerVoutCount();
            if (up_share.hasMinerExtranonce()) {
                auto en = up_share.getMinerExtranonce();
                upstream_received_extranonce.assign(en.begin(), en.end());
            }
        }
        return {stratum::capnp::ShareStatus::ACCEPTED, "", true, std::nullopt};
    });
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
    pool_cfg.vardiff.target_share_interval_s = 0.0; // Keep difficulty constant across rapid unit-test loop for exact 1:3 ratio
    pool_cfg.vardiff.min_shares_for_retarget = 100;

    auto pool = std::make_unique<stratum_local::StratumPool>(io_context, pool_cfg);
    pool->start().detach([](kj::Exception&&) {});

    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);
    assert(pool->isUpstreamConnected());

    auto client_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", pool_port).wait(waitScope);

    // 3. Connect Miner Alice (plain worker identity "alice_rig1" — NO address in userIdentity!)
    std::string alice_clean;
    std::vector<uint8_t> alice_script;
    assert(stratum_local::PplnsLedger::parseAddress("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4", alice_clean, alice_script));
    auto alice_miner = client_addr->connect().wait(waitScope);
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("alice_rig1");
        req.setNominalHashRate(500000000000ULL);
        writeFrame(*alice_miner, reg_msg).wait(waitScope);
    }
    readFrame(*alice_miner).wait(waitScope); // RegResp
    readFrame(*alice_miner).wait(waitScope); // SetTarget
    uint64_t job1_unallocated_sats = 0;
    {
        auto words = readFrame(*alice_miner).wait(waitScope); // Job 1
        capnp::FlatArrayMessageReader reader(words);
        auto job1 = reader.getRoot<stratum::capnp::StratumMessage>().getMiningJob();
        job1_unallocated_sats = job1.getUnallocatedSats();
        // On cold start (0 shares in window), 99% of 312.5M = 309,375,000 sats is left in unallocatedSats!
        assert(job1_unallocated_sats == 309375000ULL);
    }

    // 4. Connect Miner Bob (plain worker identity "bob_rig2" — NO address in userIdentity!)
    std::string bob_clean;
    std::vector<uint8_t> bob_script;
    assert(stratum_local::PplnsLedger::parseAddress("1A1zP1eP5QGefi2DMPTfTL5SLmv7DivfNa", bob_clean, bob_script));
    auto bob_miner = client_addr->connect().wait(waitScope);
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("bob_rig2");
        req.setNominalHashRate(500000000000ULL);
        writeFrame(*bob_miner, reg_msg).wait(waitScope);
    }
    readFrame(*bob_miner).wait(waitScope); // RegResp
    readFrame(*bob_miner).wait(waitScope); // SetTarget
    readFrame(*bob_miner).wait(waitScope); // Job 1

    // 5. Alice submits 1 share with Alice's scriptPubKey in SubmitShare.minerVouts,
    //    Bob submits 3 shares with Bob's scriptPubKey in SubmitShare.minerVouts
    //    (PPLNS score: Alice = 25%, Bob = 75%)
    {
        uint8_t alice_vout[64];
        size_t alice_vout_len = build_coinbase_output(
            alice_vout, sizeof(alice_vout), job1_unallocated_sats, alice_script.data(), alice_script.size());

        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(1);
        sub.setJobId(1);
        sub.setMinerVoutCount(1);
        sub.setMinerVouts(capnp::Data::Reader(alice_vout, alice_vout_len));
        writeFrame(*alice_miner, sub_msg).wait(waitScope);

        auto words = readFrame(*alice_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        assert(reader.getRoot<stratum::capnp::StratumMessage>().getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
    }
    for (int i = 0; i < 3; ++i) {
        uint8_t bob_vout[64];
        size_t bob_vout_len = build_coinbase_output(
            bob_vout, sizeof(bob_vout), job1_unallocated_sats, bob_script.data(), bob_script.size());

        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(static_cast<uint8_t>(2 + i));
        sub.setJobId(1);
        sub.setMinerVoutCount(1);
        sub.setMinerVouts(capnp::Data::Reader(bob_vout, bob_vout_len));
        writeFrame(*bob_miner, sub_msg).wait(waitScope);

        auto words = readFrame(*bob_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        assert(reader.getRoot<stratum::capnp::StratumMessage>().getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
    }

    assert(pool->ledger().shareCount() == 4);
    assert(pool->ledger().activeContributorCount() == 2);
    std::cout << "  [PASS] Accountless shares recorded in pool PPLNS ledger via SubmitShare.minerVouts!" << std::endl;

    // 6. Upstream Bitcoin Node delivers new block template (Job 2) with a 2% upstream server fee (6,250,000 sats)
    auto job2_bytes = make_node_template_bytes(2, 312500000ULL, 6250000ULL);
    node_server.queueBroadcast(job2_bytes);
    node_server.processPendingBroadcasts();

    // 7. Verify Alice receives synthesized Job 2 with associative V_pool || T_up + finder unallocatedSats
    std::vector<uint8_t> alice_job2_bytes;
    {
        auto words = readFrame(*alice_miner).wait(waitScope);
        auto raw = words.asBytes();
        alice_job2_bytes.assign(raw.begin(), raw.end());
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        auto job = msg.getMiningJob();
        assert(job.getJobId() == 2);
        assert(job.getTotalSats() == 312500000ULL);
        assert(job.getUnallocatedSats() == pool_cfg.pplns.finder_reward_sats); // 546 sats reserved for active share's minerVouts
        // 5 outputs (V_pool || T_up): [0] Bob (75%), [1] Alice (25%), [2] Pool fee (1%), [3] Upstream fee (6.25M), [4] SegWit commitment (0)
        assert(job.getTemplateVoutCount() == 5);
        std::cout << "  [PASS] Miner received synthesized PPLNS block template with "
                  << job.getTemplateVoutCount() << " on-chain coinbase outputs and "
                  << job.getUnallocatedSats() << " sats finder unallocatedSats!" << std::endl;
    }

    // 8. Verify Bob also receives byte-identical Job 2
    {
        auto words = readFrame(*bob_miner).wait(waitScope);
        auto raw = words.asBytes();
        std::vector<uint8_t> bob_job2_bytes(raw.begin(), raw.end());
        assert(alice_job2_bytes == bob_job2_bytes);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        assert(msg.getMiningJob().getJobId() == 2);
    }

    // 8b. Alice submits a share on Job 2 claiming the 546-sat finder reward.
    //     Since node_server's default target is regtest (0x207fffff) or diff 1, let's set node_server's
    //     target to all-0xFF so any hash meets the upstream target and verify StratumPool forwards
    //     minerVouts_up = V_miner (1 output) || V_pool (3 outputs: Bob, Alice, Pool Fee) = 4 outputs!
    {
        uint8_t finder_vout[64];
        size_t finder_vout_len = build_coinbase_output(
            finder_vout, sizeof(finder_vout), pool_cfg.pplns.finder_reward_sats, alice_script.data(), alice_script.size());

        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(10);
        sub.setJobId(2);
        uint8_t en2[4] = {0x11, 0x00, 0x00, 0x05};
        sub.setMinerExtranonce(capnp::Data::Reader(en2, 4));
        sub.setNonce(0x12345678U);
        sub.setNtime(1700000000U);
        sub.setVersion(0x20000000U);
        sub.setMinerVoutCount(1);
        sub.setMinerVouts(capnp::Data::Reader(finder_vout, finder_vout_len));
        writeFrame(*alice_miner, sub_msg).wait(waitScope);

        auto words = readFrame(*alice_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        assert(reader.getRoot<stratum::capnp::StratumMessage>().getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);

        io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(waitScope);
        assert(upstream_share_received);
        assert(upstream_received_vout_count == 4); // 1 finder output + 3 pool PPLNS outputs (Bob, Alice, Pool fee)
        assert(!upstream_received_extranonce.empty());
        std::cout << "  [PASS] Pool forwarded upstream-qualifying share with associative V_miner || V_pool ("
                  << upstream_received_vout_count << " outputs)!" << std::endl;
    }

    // 9. Upstream sends Job 3 with 100% allocated upstream (unallocatedSats == 0) -> Pool MUST reject it!
    assert(pool->rejectedUpstreamJobs() == 0);
    auto job3_fully_allocated = make_node_template_bytes(3, 312500000ULL, 312500000ULL);
    node_server.queueBroadcast(job3_fully_allocated);
    node_server.processPendingBroadcasts();
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(waitScope);
    assert(pool->rejectedUpstreamJobs() == 1);
    std::cout << "  [PASS] Pool rejected upstream template with unallocatedSats == 0!" << std::endl;

    pool->stop();
    std::cout << "  [PASS] Micro-pool PPLNS end-to-end test passed successfully!" << std::endl;
}

void test_pool_vardiff_e2e() {
    std::cout << "[RUN] test_pool_vardiff_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t node_port = 29792;
    const uint16_t pool_port = 29793;

    stratum_local::StratumTcpServer node_server(node_port);
    node_server.setCurrentJob(make_node_template_bytes(1, 312500000ULL));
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

    stratum_local::PoolConfig pool_cfg;
    pool_cfg.upstream_endpoint = stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(node_port));
    pool_cfg.listen_endpoint = stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(pool_port));

    auto pool = std::make_unique<stratum_local::StratumPool>(io_context, pool_cfg);
    pool->start().detach([](kj::Exception&&) {});

    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);
    assert(pool->isUpstreamConnected());

    auto client_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", pool_port).wait(waitScope);

    std::string miner_clean;
    std::vector<uint8_t> miner_script;
    assert(stratum_local::PplnsLedger::parseAddress("bc1qw508d6qejxtdg4y5r3zarvary0c5xw7kv8f3t4", miner_clean, miner_script));

    auto miner = client_addr->connect().wait(waitScope);
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("bitaxe_worker");
        req.setNominalHashRate(500000000000ULL); // 500 GH/s -> initial diff ~1164
        writeFrame(*miner, reg_msg).wait(waitScope);
    }

    readFrame(*miner).wait(waitScope); // RegisterResponse
    double initial_diff = 0.0;
    {
        auto words = readFrame(*miner).wait(waitScope); // Initial SetTarget
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isSetTarget());
        auto tgt = msg.getSetTarget().getTarget();
        assert(tgt.size() == 32);
        std::array<uint8_t, 32> target_arr{};
        std::memcpy(target_arr.data(), tgt.begin(), 32);
        initial_diff = stratum_local::difficulty_from_target(target_arr);
        assert(initial_diff > 1150.0 && initial_diff < 1180.0);
    }

    uint64_t unallocated_sats = 0;
    {
        auto words = readFrame(*miner).wait(waitScope); // Initial MiningJob
        capnp::FlatArrayMessageReader reader(words);
        unallocated_sats = reader.getRoot<stratum::capnp::StratumMessage>().getMiningJob().getUnallocatedSats();
    }

    // Submit rapid shares to trigger Vardiff step-up SetTarget frame
    uint8_t vout[64];
    size_t vout_len = build_coinbase_output(vout, sizeof(vout), unallocated_sats, miner_script.data(), miner_script.size());

    bool received_retarget = false;
    double new_diff = 0.0;
    for (int i = 1; i <= 4; ++i) {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(static_cast<uint8_t>(i));
        sub.setJobId(1);
        sub.setMinerVoutCount(1);
        sub.setMinerVouts(capnp::Data::Reader(vout, vout_len));
        writeFrame(*miner, sub_msg).wait(waitScope);

        auto words = readFrame(*miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        if (msg.isSetTarget()) {
            received_retarget = true;
            auto tgt = msg.getSetTarget().getTarget();
            std::array<uint8_t, 32> target_arr{};
            std::memcpy(target_arr.data(), tgt.begin(), 32);
            new_diff = stratum_local::difficulty_from_target(target_arr);
            // Read the following ShareResponse frame
            auto ack_words = readFrame(*miner).wait(waitScope);
            capnp::FlatArrayMessageReader ack_reader(ack_words);
            assert(ack_reader.getRoot<stratum::capnp::StratumMessage>().getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
            break;
        } else {
            assert(msg.isShareResponse());
            assert(msg.getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        }
    }

    assert(received_retarget);
    assert(new_diff > initial_diff * 3.5);
    std::cout << "  [PASS] Pool Vardiff verified: initial diff=" << initial_diff
              << " stepped up to diff=" << new_diff << " on rapid shares!" << std::endl;

    pool->stop();
}

int main() {
    test_pool_pplns_onchain_payouts_e2e();
    test_pool_vardiff_e2e();
    std::cout << "\n>>> ALL STRATUM POOL TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
