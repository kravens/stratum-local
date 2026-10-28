#include "stratum-local/failover_arbiter.h"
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

std::vector<uint8_t> make_job_bytes(uint32_t job_id, uint64_t total_sats, uint8_t fill_byte = 0x11) {
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto job = root.initMiningJob();

    job.setJobId(job_id);
    job.setHeight(840001);
    job.setVersion(0x20000000);
    std::array<uint8_t, 32> prevhash{};
    prevhash.fill(fill_byte);
    job.setPrevHash(capnp::Data::Reader(prevhash.data(), 32));
    job.setNbits(0x1d00ffff);
    job.setNtime(1700000000);
    job.setTotalSats(total_sats);
    job.setCoinbaseVersion(2);
    job.setCoinbaseSequence(0xfffffffe);
    job.setCoinbaseLockTime(840000);
    job.setTxCount(1);

    auto head = stratum_local::encode_bip34_height(840001);
    head.push_back(0x42);
    job.setScriptSigHead(capnp::Data::Reader(head.data(), head.size()));

    std::vector<uint8_t> tvouts = {
        0x00, 0xF2, 0x05, 0x2A, 0x01, 0x00, 0x00, 0x00,
        0x19,
        0x76, 0xa9, 0x14,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,
        0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14,
        0x88, 0xac
    };
    job.setTemplateVouts(capnp::Data::Reader(tvouts.data(), tvouts.size()));
    job.setTemplateVoutCount(1);

    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    return std::vector<uint8_t>(bytes.begin(), bytes.end());
}

std::shared_ptr<stratum_local::VardiffEngine> make_easy_vardiff() {
    // The arbiter registers with nominalHashRate 0, so it receives the mock pool's
    // initial target. A trivial target lets synthesized test shares pass the
    // arbiter's upstream-target filter.
    stratum_local::VardiffConfig cfg;
    cfg.initial_difficulty = 1e-30;
    cfg.min_difficulty = 1e-30;
    return std::make_shared<stratum_local::VardiffEngine>(cfg);
}

} // anonymous namespace

void test_failover_hot_standby_e2e() {
    std::cout << "[RUN] test_failover_hot_standby_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t primary_port = 29770;
    const uint16_t backup_port = 29771;
    const uint16_t downstream_port = 29772;

    // 1. Start Primary Upstream Server
    stratum_local::StratumTcpServer primary_server(primary_port);
    primary_server.setCurrentJob(make_job_bytes(101, 312500000ULL));
    // The arbiter registers with nominalHashRate 0, so it receives the mock pool's
    // initial target. Give both mock pools a trivial target so synthesized test
    // shares pass the arbiter's upstream-target filter.
    auto mock_vardiff = make_easy_vardiff();
    primary_server.setVardiffEngine(mock_vardiff);
    bool primary_share_received = false;
    std::vector<uint8_t> primary_received_en;
    primary_server.setAsyncShareCallback([&primary_share_received, &primary_received_en](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        primary_share_received = true;
        assert(share.getJobId() == 101);
        if (share.hasMinerExtranonce()) {
            auto r = share.getMinerExtranonce();
            primary_received_en.assign(r.begin(), r.end());
        }
        stratum_local::StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::ACCEPTED;
        res.reason = "";
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(res);
    });

    auto primary_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", primary_port).wait(waitScope);
    auto primary_receiver = primary_addr->listen();

    struct UpstreamLoop {
        static kj::Promise<void> loop(stratum_local::StratumTcpServer& s, kj::ConnectionReceiver& r) {
            return r.accept().then([&s, &r](kj::Own<kj::AsyncIoStream> stream) {
                s.acceptSession(kj::mv(stream)).detach([](kj::Exception&&) {});
                return loop(s, r);
            });
        }
    };
    UpstreamLoop::loop(primary_server, *primary_receiver).detach([](kj::Exception&&) {});

    // 2. Start Backup Upstream Server
    stratum_local::StratumTcpServer backup_server(backup_port);
    backup_server.setCurrentJob(make_job_bytes(202, 312500000ULL));
    backup_server.setVardiffEngine(mock_vardiff);
    bool backup_share_received = false;
    backup_server.setAsyncShareCallback([&backup_share_received](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        backup_share_received = true;
        assert(share.getJobId() == 202 || share.getJobId() == 203);
        stratum_local::StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::ACCEPTED;
        res.reason = "";
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(res);
    });

    auto backup_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", backup_port).wait(waitScope);
    auto backup_receiver = backup_addr->listen();
    UpstreamLoop::loop(backup_server, *backup_receiver).detach([](kj::Exception&&) {});

    // 3. Start Failover Arbiter
    stratum_local::FailoverConfig arbiter_cfg;
    arbiter_cfg.upstreams = {
        stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(primary_port)),
        stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(backup_port))
    };
    arbiter_cfg.listen_endpoint = stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(downstream_port));
    arbiter_cfg.policy = stratum_local::FailoverPolicy::HOT_STANDBY;

    auto arbiter = std::make_unique<stratum_local::FailoverArbiter>(io_context, arbiter_cfg);
    arbiter->start().detach([](kj::Exception&& e) {
        std::cerr << "Arbiter start error: " << e.getDescription().cStr() << std::endl;
    });

    // Allow connections to establish
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);
    assert(arbiter->isUpstreamConnected(0));
    assert(arbiter->isUpstreamConnected(1));
    assert(arbiter->activeUpstreamIndex() == 0);

    // 4. Downstream miner connects
    auto client_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", downstream_port).wait(waitScope);
    auto client = client_addr->connect().wait(waitScope);

    // Register
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("miner_01");
        req.setNominalHashRate(500000000000ULL);
        req.setUserAgent("Bitaxe/1.0");
        writeFrame(*client, reg_msg).wait(waitScope);
    }

    // Read RegisterResponse, SetTarget, MiningJob
    {
        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        assert(reader.getRoot<stratum::capnp::StratumMessage>().isRegisterResponse());
    }
    {
        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        assert(reader.getRoot<stratum::capnp::StratumMessage>().isSetTarget());
    }
    uint32_t virt_job_id_1 = 0;
    {
        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        virt_job_id_1 = msg.getMiningJob().getJobId();
        std::cout << "  [PASS] Miner received initial job with virtual id=" << virt_job_id_1 << std::endl;
    }

    // Submit share for virtual job 1 (should route to primary upstream)
    {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(10);
        sub.setJobId(virt_job_id_1);
        uint8_t en2[3] = {0x11, 0x22, 0x33};
        sub.setMinerExtranonce(capnp::Data::Reader(en2, 3));
        sub.setNonce(0x00000002);
        sub.setNtime(1700000000);
        sub.setVersion(0x20000000);
        writeFrame(*client, sub_msg).wait(waitScope);

        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isShareResponse());
        assert(msg.getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        assert(primary_share_received);
        // Upstream session prefix + failover downstream session prefix + miner counter.
        assert(primary_received_en.size() == 5);
        assert(primary_received_en[0] == 0x00); // Upstream sessionExtranonce
        assert(primary_received_en[1] == 0x00); // Failover allocated downstream prefix
        assert(primary_received_en[2] == 0x11);
        assert(primary_received_en[3] == 0x22);
        assert(primary_received_en[4] == 0x33);
        std::cout << "  [PASS] Primary upstream verified share with associative extranonce chaining!" << std::endl;
    }

    // 5. Simulate Primary Failure (close primary listener and disconnect active sessions)
    primary_receiver = nullptr;
    primary_server.disconnectAllSessions();

    // Trigger failover wait
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);

    // Miner receives new job from backup without reconnecting
    uint32_t virt_job_id_2 = 0;
    {
        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        virt_job_id_2 = msg.getMiningJob().getJobId();
        assert(virt_job_id_2 != virt_job_id_1);
        std::cout << "  [PASS] Miner received failover job with virtual id=" << virt_job_id_2 << std::endl;
    }

    // Miner submits share for virtual job 2 (should route to backup upstream)
    {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(11);
        sub.setJobId(virt_job_id_2);
        uint8_t en2[3] = {0x55, 0x66, 0x77};
        sub.setMinerExtranonce(capnp::Data::Reader(en2, 3));
        sub.setNonce(0x00000004);
        sub.setNtime(1700000000);
        sub.setVersion(0x20000000);
        writeFrame(*client, sub_msg).wait(waitScope);

        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isShareResponse());
        assert(msg.getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        assert(backup_share_received);
        std::cout << "  [PASS] Backup upstream verified and acknowledged share!" << std::endl;
    }

    // 6. Test Subsequent Job Update from Backup
    backup_share_received = false;
    auto backup_job_bytes_2 = make_job_bytes(203, 312500000ULL, 0x22);
    backup_server.queueBroadcast(backup_job_bytes_2);
    backup_server.processPendingBroadcasts();

    uint32_t virt_job_id_3 = 0;
    {
        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        virt_job_id_3 = msg.getMiningJob().getJobId();
        assert(virt_job_id_3 != virt_job_id_2);
        std::cout << "  [PASS] Miner received updated job from backup with virtual id=" << virt_job_id_3 << std::endl;
    }

    // Submit share for job 203
    {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(12);
        sub.setJobId(virt_job_id_3);
        uint8_t en2[3] = {0x99, 0x88, 0x77};
        sub.setMinerExtranonce(capnp::Data::Reader(en2, 3));
        sub.setNonce(0x00000005);
        sub.setNtime(1700000000);
        sub.setVersion(0x20000000);
        writeFrame(*client, sub_msg).wait(waitScope);

        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isShareResponse());
        assert(msg.getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        assert(backup_share_received);
        std::cout << "  [PASS] Backup verified share for updated job 203!" << std::endl;
    }

    arbiter->stop();
    std::cout << "  [PASS] Hot standby failover test completed successfully!" << std::endl;
}

void test_failover_highest_reward_policy() {
    std::cout << "[RUN] test_failover_highest_reward_policy..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t u1_port = 29773;
    const uint16_t u2_port = 29774;
    const uint16_t downstream_port = 29775;

    // Upstream 1: lower fees (3.14 BTC total)
    stratum_local::StratumTcpServer u1_server(u1_port);
    u1_server.setCurrentJob(make_job_bytes(10, 314000000ULL, 0xaa));
    u1_server.setVardiffEngine(make_easy_vardiff());
    auto u1_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", u1_port).wait(waitScope);
    auto u1_receiver = u1_addr->listen();

    // Upstream 2: higher fees (3.25 BTC total)
    stratum_local::StratumTcpServer u2_server(u2_port);
    u2_server.setCurrentJob(make_job_bytes(20, 325000000ULL, 0xaa));
    u2_server.setVardiffEngine(make_easy_vardiff());
    bool u2_share_received = false;
    u2_server.setAsyncShareCallback([&u2_share_received](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        u2_share_received = true;
        assert(share.getJobId() == 20);
        stratum_local::StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::ACCEPTED;
        res.reason = "";
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(res);
    });
    auto u2_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", u2_port).wait(waitScope);
    auto u2_receiver = u2_addr->listen();

    struct Loop {
        static kj::Promise<void> loop(stratum_local::StratumTcpServer& s, kj::ConnectionReceiver& r) {
            return r.accept().then([&s, &r](kj::Own<kj::AsyncIoStream> stream) {
                s.acceptSession(kj::mv(stream)).detach([](kj::Exception&&) {});
                return loop(s, r);
            });
        }
    };
    Loop::loop(u1_server, *u1_receiver).detach([](kj::Exception&&) {});
    Loop::loop(u2_server, *u2_receiver).detach([](kj::Exception&&) {});

    // Start Arbiter with HIGHEST_REWARD
    stratum_local::FailoverConfig arbiter_cfg;
    arbiter_cfg.upstreams = {
        stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(u1_port)),
        stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(u2_port))
    };
    arbiter_cfg.listen_endpoint = stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(downstream_port));
    arbiter_cfg.policy = stratum_local::FailoverPolicy::HIGHEST_REWARD;

    auto arbiter = std::make_unique<stratum_local::FailoverArbiter>(io_context, arbiter_cfg);
    arbiter->start().detach([](kj::Exception&&) {});

    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);

    // Upstream 2 has higher reward (3.25 BTC > 3.14 BTC), so it must be selected
    assert(arbiter->activeUpstreamIndex() == 1);
    std::cout << "  [PASS] Arbiter selected Upstream 2 based on higher fee yield!" << std::endl;

    // Connect miner and submit
    auto client_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", downstream_port).wait(waitScope);
    auto client = client_addr->connect().wait(waitScope);

    // Register
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("miner_reward");
        req.setNominalHashRate(500000000000ULL);
        writeFrame(*client, reg_msg).wait(waitScope);
    }
    // Read responses
    readFrame(*client).wait(waitScope); // RegResp
    readFrame(*client).wait(waitScope); // SetTarget
    uint32_t virt_id = 0;
    {
        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        virt_id = msg.getMiningJob().getJobId();
        assert(msg.getMiningJob().getTotalSats() == 325000000ULL);
        std::cout << "  [PASS] Miner received the higher-yield template (" << msg.getMiningJob().getTotalSats() << " sats)" << std::endl;
    }

    // Submit share
    {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(1);
        sub.setJobId(virt_id);
        writeFrame(*client, sub_msg).wait(waitScope);

        auto words = readFrame(*client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isShareResponse());
        assert(msg.getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        assert(u2_share_received);
        std::cout << "  [PASS] Share correctly forwarded to highest-yield upstream!" << std::endl;
    }

    arbiter->stop();
    std::cout << "  [PASS] Highest reward policy test completed successfully!" << std::endl;
}

void test_failover_network_magic_mismatch_rejection() {
    std::cout << "[TEST] Running test_failover_network_magic_mismatch_rejection..." << std::endl;
    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t primary_port = 29790;
    const uint16_t backup_port = 29791;
    const uint16_t downstream_port = 29792;

    // 1. Primary server on Mainnet (0xD9B4BEF9)
    stratum_local::StratumTcpServer primary_server(primary_port);
    primary_server.setNetworkMagic(0xD9B4BEF9);
    primary_server.setCurrentJob(make_job_bytes(101, 312500000ULL));

    auto primary_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", primary_port).wait(waitScope);
    auto primary_receiver = primary_addr->listen();

    struct UpstreamLoop {
        static kj::Promise<void> loop(stratum_local::StratumTcpServer& s, kj::ConnectionReceiver& r) {
            return r.accept().then([&s, &r](kj::Own<kj::AsyncIoStream> stream) {
                s.acceptSession(kj::mv(stream)).detach([](kj::Exception&&) {});
                return loop(s, r);
            });
        }
    };
    UpstreamLoop::loop(primary_server, *primary_receiver).detach([](kj::Exception&&) {});

    // 2. Backup server on mismatched network (0x11223344)
    stratum_local::StratumTcpServer backup_server(backup_port);
    backup_server.setNetworkMagic(0x11223344);
    backup_server.setCurrentJob(make_job_bytes(202, 312500000ULL));

    auto backup_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", backup_port).wait(waitScope);
    auto backup_receiver = backup_addr->listen();
    UpstreamLoop::loop(backup_server, *backup_receiver).detach([](kj::Exception&&) {});

    // 3. Start Failover Arbiter
    stratum_local::FailoverConfig arbiter_cfg;
    arbiter_cfg.upstreams = {
        stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(primary_port)),
        stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(backup_port))
    };
    arbiter_cfg.listen_endpoint = stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(downstream_port));
    arbiter_cfg.policy = stratum_local::FailoverPolicy::HOT_STANDBY;

    auto arbiter = std::make_unique<stratum_local::FailoverArbiter>(io_context, arbiter_cfg);
    arbiter->start().detach([](kj::Exception&&) {});

    // Allow connections to establish and handshakes to finish
    io_context.provider->getTimer().afterDelay(150 * kj::MILLISECONDS).wait(waitScope);

    // Upstream 0 (matching/first) is connected
    assert(arbiter->isUpstreamConnected(0));
    // Upstream 1 (mismatched magic 0x11223344 != 0xD9B4BEF9) is REJECTED
    assert(!arbiter->isUpstreamConnected(1));

    arbiter->stop();
    std::cout << "  [PASS] Network magic mismatch across upstreams correctly rejected!" << std::endl;
}

int main() {
    test_failover_hot_standby_e2e();
    test_failover_highest_reward_policy();
    test_failover_network_magic_mismatch_rejection();
    std::cout << "\n>>> ALL FAILOVER TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
