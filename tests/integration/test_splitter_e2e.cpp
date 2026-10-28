#include "stratum-local/hashrate_splitter.h"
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

struct AcceptLoop {
    static kj::Promise<void> loop(stratum_local::StratumTcpServer& s, kj::ConnectionReceiver& r) {
        return r.accept().then([&s, &r](kj::Own<kj::AsyncIoStream> stream) {
            s.acceptSession(kj::mv(stream)).detach([](kj::Exception&&) {});
            return loop(s, r);
        });
    }
};

} // anonymous namespace

void test_splitter_tag_routing_e2e() {
    std::cout << "[RUN] test_splitter_tag_routing_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t solo_port = 29780;
    const uint16_t ocean_port = 29781;
    const uint16_t splitter_port = 29782;

    // Upstream 0: Solo Pool (job 100)
    stratum_local::StratumTcpServer solo_server(solo_port);
    solo_server.setCurrentJob(make_job_bytes(100, 312500000ULL, 0x11));
    bool solo_share_received = false;
    solo_server.setAsyncShareCallback([&solo_share_received](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        solo_share_received = true;
        assert(share.getJobId() == 100);
        stratum_local::StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::ACCEPTED;
        res.reason = "";
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(res);
    });
    auto solo_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", solo_port).wait(waitScope);
    auto solo_rx = solo_addr->listen();
    AcceptLoop::loop(solo_server, *solo_rx).detach([](kj::Exception&&) {});

    // Upstream 1: Ocean Pool (job 200)
    stratum_local::StratumTcpServer ocean_server(ocean_port);
    ocean_server.setCurrentJob(make_job_bytes(200, 312500000ULL, 0x22));
    bool ocean_share_received = false;
    ocean_server.setAsyncShareCallback([&ocean_share_received](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        ocean_share_received = true;
        assert(share.getJobId() == 200);
        stratum_local::StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::ACCEPTED;
        res.reason = "";
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(res);
    });
    auto ocean_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", ocean_port).wait(waitScope);
    auto ocean_rx = ocean_addr->listen();
    AcceptLoop::loop(ocean_server, *ocean_rx).detach([](kj::Exception&&) {});

    // Splitter configuration
    stratum_local::SplitterConfig cfg;
    cfg.routes = {
        stratum_local::SplitterRouteConfig{
            stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(solo_port)), "solo", 1.0
        },
        stratum_local::SplitterRouteConfig{
            stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(ocean_port)), "ocean", 1.0
        }
    };
    cfg.listen_endpoint = stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(splitter_port));

    auto splitter = std::make_unique<stratum_local::HashrateSplitter>(io_context, cfg);
    splitter->start().detach([](kj::Exception&&) {});

    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);
    assert(splitter->isUpstreamConnected(0));
    assert(splitter->isUpstreamConnected(1));

    // Connect Solo Miner
    auto client_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", splitter_port).wait(waitScope);
    auto solo_miner = client_addr->connect().wait(waitScope);
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("alice.miner_solo");
        req.setNominalHashRate(500000000000ULL);
        writeFrame(*solo_miner, reg_msg).wait(waitScope);
    }
    // Read RegResp, SetTarget, MiningJob
    readFrame(*solo_miner).wait(waitScope);
    readFrame(*solo_miner).wait(waitScope);
    {
        auto words = readFrame(*solo_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        assert(msg.getMiningJob().getJobId() == 100);
        std::cout << "  [PASS] Solo miner received solo template (job 100)" << std::endl;
    }

    // Connect Ocean Miner
    auto ocean_miner = client_addr->connect().wait(waitScope);
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("alice.miner_ocean");
        req.setNominalHashRate(500000000000ULL);
        writeFrame(*ocean_miner, reg_msg).wait(waitScope);
    }
    readFrame(*ocean_miner).wait(waitScope);
    readFrame(*ocean_miner).wait(waitScope);
    {
        auto words = readFrame(*ocean_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        assert(msg.getMiningJob().getJobId() == 200);
        std::cout << "  [PASS] Ocean miner received ocean template (job 200)" << std::endl;
    }

    // Submit share from Solo Miner
    {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(1);
        sub.setJobId(100);
        writeFrame(*solo_miner, sub_msg).wait(waitScope);

        auto words = readFrame(*solo_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isShareResponse());
        assert(msg.getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        assert(solo_share_received);
        assert(!ocean_share_received);
        std::cout << "  [PASS] Solo share correctly routed to solo pool only!" << std::endl;
    }

    // Submit share from Ocean Miner
    {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(2);
        sub.setJobId(200);
        writeFrame(*ocean_miner, sub_msg).wait(waitScope);

        auto words = readFrame(*ocean_miner).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isShareResponse());
        assert(msg.getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        assert(ocean_share_received);
        std::cout << "  [PASS] Ocean share correctly routed to ocean pool only!" << std::endl;
    }

    assert(splitter->activeWorkersOnUpstream(0) == 1);
    assert(splitter->activeWorkersOnUpstream(1) == 1);

    splitter->stop();
    std::cout << "  [PASS] Tag routing test completed successfully!" << std::endl;
}

void test_splitter_hashrate_weights_e2e() {
    std::cout << "[RUN] test_splitter_hashrate_weights_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t p1_port = 29783;
    const uint16_t p2_port = 29784;
    const uint16_t splitter_port = 29785;

    stratum_local::StratumTcpServer p1_server(p1_port);
    p1_server.setCurrentJob(make_job_bytes(1, 312500000ULL));
    auto p1_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p1_port).wait(waitScope);
    auto p1_rx = p1_addr->listen();
    AcceptLoop::loop(p1_server, *p1_rx).detach([](kj::Exception&&) {});

    stratum_local::StratumTcpServer p2_server(p2_port);
    p2_server.setCurrentJob(make_job_bytes(2, 312500000ULL));
    auto p2_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p2_port).wait(waitScope);
    auto p2_rx = p2_addr->listen();
    AcceptLoop::loop(p2_server, *p2_rx).detach([](kj::Exception&&) {});

    // Splitter with 70% / 30% weight
    stratum_local::SplitterConfig cfg;
    cfg.routes = {
        stratum_local::SplitterRouteConfig{
            stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(p1_port)), "", 70.0
        },
        stratum_local::SplitterRouteConfig{
            stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(p2_port)), "", 30.0
        }
    };
    cfg.listen_endpoint = stratum_local::Endpoint::parse("tcp://127.0.0.1:" + std::to_string(splitter_port));

    auto splitter = std::make_unique<stratum_local::HashrateSplitter>(io_context, cfg);
    splitter->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(waitScope);

    auto client_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", splitter_port).wait(waitScope);

    // Connect 10 miners of 100 GH/s each
    std::vector<kj::Own<kj::AsyncIoStream>> miners;
    for (int i = 0; i < 10; ++i) {
        auto m = client_addr->connect().wait(waitScope);
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("worker_" + std::to_string(i));
        req.setNominalHashRate(100000000000ULL); // 100 GH/s
        writeFrame(*m, reg_msg).wait(waitScope);

        // Read register response
        auto words = readFrame(*m).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        assert(reader.getRoot<stratum::capnp::StratumMessage>().isRegisterResponse());

        readFrame(*m).wait(waitScope); // SetTarget
        readFrame(*m).wait(waitScope); // Job

        miners.push_back(kj::mv(m));
    }

    size_t w1 = splitter->activeWorkersOnUpstream(0);
    size_t w2 = splitter->activeWorkersOnUpstream(1);
    uint64_t hr1 = splitter->allocatedHashrateOnUpstream(0);
    uint64_t hr2 = splitter->allocatedHashrateOnUpstream(1);

    std::cout << "  [SPLIT] Upstream 1 (70%): " << w1 << " workers (" << (static_cast<double>(hr1) / 1e9) << " GH/s)\n";
    std::cout << "  [SPLIT] Upstream 2 (30%): " << w2 << " workers (" << (static_cast<double>(hr2) / 1e9) << " GH/s)\n";

    assert(w1 == 7);
    assert(w2 == 3);
    assert(hr1 == 700000000000ULL);
    assert(hr2 == 300000000000ULL);
    std::cout << "  [PASS] Hashrate perfectly partitioned 70/30 across upstreams!" << std::endl;

    // Disconnect worker 0 (from Upstream 0) and worker 1 (from Upstream 1)
    miners[0] = nullptr;
    miners[1] = nullptr;
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(waitScope);

    assert(splitter->activeWorkersOnUpstream(0) == 6);
    assert(splitter->allocatedHashrateOnUpstream(0) == 600000000000ULL);
    assert(splitter->activeWorkersOnUpstream(1) == 2);
    assert(splitter->allocatedHashrateOnUpstream(1) == 200000000000ULL);
    std::cout << "  [PASS] Disconnect cleanly released workers and hashrate allocations!" << std::endl;

    splitter->stop();
    std::cout << "  [PASS] Hashrate weights test completed successfully!" << std::endl;
}

int main() {
    test_splitter_tag_routing_e2e();
    test_splitter_hashrate_weights_e2e();
    std::cout << "\n>>> ALL SPLITTER TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
