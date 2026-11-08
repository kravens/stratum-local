#include "stratum-local/common.h"
#include "stratum-local/framing.h"
#include "stratum-local/router/stratum_router.h"
#include "stratum-local/tcp_server.h"
#include "proto/stratum.capnp.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/async-io.h>

#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace {

using stratum_local::makeJobBuffer;
using stratum_local::readFrame;
using stratum_local::writeFrame;
using stratum_local::runServerAcceptLoop;

struct InitialJob {
    uint32_t job_id{0};
    uint64_t total_sats{0};
    std::vector<uint8_t> template_graffiti;
    std::vector<uint8_t> session_extranonce;
};

std::vector<uint8_t> make_job_bytes(uint32_t job_id, uint64_t total_sats,
                                    uint8_t fill_byte = 0x11, uint32_t height = 840001,
                                    const std::vector<uint8_t>& template_graffiti = {},
                                    uint8_t graffiti_budget = 0,
                                    uint16_t script_sig_len = 0) {
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto job = root.initMiningJob();

    job.setJobId(job_id);
    job.setHeight(height);
    job.setVersion(0x20000000);
    std::array<uint8_t, 32> prevhash{};
    prevhash.fill(fill_byte);
    job.setPrevHash(capnp::Data::Reader(prevhash.data(), 32));
    job.setNbits(0x1d00ffff);
    job.setNtime(1700000000);
    job.setTotalSats(total_sats);
    job.setCoinbaseVersion(2);
    job.setCoinbaseSequence(0xfffffffe);
    job.setCoinbaseLockTime(height > 0 ? height - 1 : 0);
    job.setTxCount(1);

    auto head = stratum_local::encode_bip34_height(height);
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
    if (!template_graffiti.empty()) {
        job.setTemplateGraffiti(capnp::Data::Reader(template_graffiti.data(), template_graffiti.size()));
    }
    job.setGraffitiBudget(graffiti_budget);
    if (script_sig_len > 0) {
        job.setScriptSigLen(static_cast<uint8_t>(script_sig_len));
    }

    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    return std::vector<uint8_t>(bytes.begin(), bytes.end());
}

std::shared_ptr<stratum_local::VardiffEngine> make_easy_vardiff() {
    stratum_local::VardiffConfig cfg;
    cfg.initial_difficulty = 1e-30;
    cfg.min_difficulty = 1e-30;
    return std::make_shared<stratum_local::VardiffEngine>(cfg);
}

stratum_local::RouterUpstreamConfig upstream(const std::string& uri, double weight = 1.0) {
    return stratum_local::RouterUpstreamConfig{
        stratum_local::Endpoint::parse(uri), weight
    };
}

InitialJob register_miner(kj::AsyncIoStream& stream, const std::string& identity,
                          uint64_t nominal_hashrate, kj::WaitScope& wait_scope,
                          bool expect_target = true) {
    ::capnp::MallocMessageBuilder reg_builder;
    auto root = reg_builder.initRoot<stratum::capnp::StratumMessage>();
    auto req = root.initRegisterRequest();
    req.setUserIdentity(identity);
    req.setNominalHashRate(nominal_hashrate);
    writeFrame(stream, reg_builder).wait(wait_scope);

    auto reg_words = readFrame(stream).wait(wait_scope);
    capnp::FlatArrayMessageReader reg_reader(reg_words);
    auto reg_msg = reg_reader.getRoot<stratum::capnp::StratumMessage>();
    assert(reg_msg.isRegisterResponse());
    auto session_en = reg_msg.getRegisterResponse().getSessionExtranonce();
    std::vector<uint8_t> session_extranonce(session_en.begin(), session_en.end());

    // The server omits SetTarget when the client reports zero hashrate.
    if (expect_target) {
        auto target_words = readFrame(stream).wait(wait_scope);
        capnp::FlatArrayMessageReader target_reader(target_words);
        assert(target_reader.getRoot<stratum::capnp::StratumMessage>().isSetTarget());
    }

    auto job_words = readFrame(stream).wait(wait_scope);
    capnp::FlatArrayMessageReader job_reader(job_words);
    auto msg = job_reader.getRoot<stratum::capnp::StratumMessage>();
    assert(msg.isMiningJob());
    auto job = msg.getMiningJob();
    auto tg = job.getTemplateGraffiti();
    return InitialJob{job.getJobId(), job.getTotalSats(),
                      std::vector<uint8_t>(tg.begin(), tg.end()),
                      std::move(session_extranonce)};
}

// Reads frames until a MiningJob arrives, skipping SetTarget frames the router
// may interleave (upstream vardiff retargets).
std::pair<uint32_t, uint64_t> read_job(kj::AsyncIoStream& stream, kj::WaitScope& wait_scope) {
    for (;;) {
        auto words = readFrame(stream).wait(wait_scope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        if (msg.isSetTarget()) {
            continue;
        }
        assert(msg.isMiningJob());
        auto job = msg.getMiningJob();
        return {job.getJobId(), job.getTotalSats()};
    }
}

struct ReceivedJob {
    uint32_t job_id{0};
    uint32_t base_wu{0};
};

// Reads the next MiningJob and weighs the base coinbase exactly as the router
// does, so demand assertions can name the total they expect.
ReceivedJob read_job_with_base(kj::AsyncIoStream& stream, kj::WaitScope& wait_scope) {
    for (;;) {
        auto words = readFrame(stream).wait(wait_scope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        if (msg.isSetTarget()) {
            continue;
        }
        assert(msg.isMiningJob());
        auto job = msg.getMiningJob();
        auto head = job.getScriptSigHead();
        auto tail = job.getScriptSigTail();
        auto template_graffiti = job.getTemplateGraffiti();
        auto vouts = job.getTemplateVouts();
        auto base_cb = stratum_local::assemble_legacy_coinbase(
            job.getCoinbaseVersion(),
            std::span<const uint8_t>(head.begin(), head.size()),
            std::span<const uint8_t>(tail.begin(), tail.size()),
            {}, std::span<const uint8_t>(template_graffiti.begin(), template_graffiti.size()),
            {}, {}, 0, std::span<const uint8_t>(vouts.begin(), vouts.size()),
            job.getTemplateVoutCount(), job.getCoinbaseSequence(),
            job.getCoinbaseLockTime());
        return {job.getJobId(), static_cast<uint32_t>((base_cb.size() + 16) * 4)};
    }
}

void send_weight_request(kj::AsyncIoStream& stream, uint32_t total_wu,
                        kj::WaitScope& wait_scope) {
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    root.initCoinbaseWeightRequest().setTotalDemandWu(total_wu);
    writeFrame(stream, msg).wait(wait_scope);
}

stratum::capnp::ShareStatus submit_share_status(
    kj::AsyncIoStream& stream, uint32_t share_id, uint32_t job_id,
    kj::WaitScope& wait_scope, const uint8_t* extranonce = nullptr,
    size_t extranonce_size = 0, uint32_t nonce = 1,
    std::span<const uint8_t> graffiti = {}) {
    ::capnp::MallocMessageBuilder sub_msg;
    auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
    auto sub = root.initSubmitShare();
    sub.setShareId(static_cast<uint8_t>(share_id));
    sub.setJobId(job_id);
    if (extranonce != nullptr) {
        sub.setMinerExtranonce(capnp::Data::Reader(extranonce, extranonce_size));
    }
    if (!graffiti.empty()) {
        sub.setMinerGraffiti(capnp::Data::Reader(graffiti.data(), graffiti.size()));
    }
    sub.setNonce(nonce);
    sub.setNtime(1700000000);
    sub.setVersion(0x20000000);
    writeFrame(stream, sub_msg).wait(wait_scope);

    for (;;) {
        auto words = readFrame(stream).wait(wait_scope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        if (msg.isSetTarget()) {
            continue;
        }
        assert(msg.isShareResponse());
        return msg.getShareResponse().getStatus();
    }
}

void submit_share(kj::AsyncIoStream& stream, uint32_t share_id, uint32_t job_id,
                  kj::WaitScope& wait_scope, const uint8_t* extranonce = nullptr,
                  size_t extranonce_size = 0, uint32_t nonce = 1,
                  std::span<const uint8_t> graffiti = {}) {
    assert(submit_share_status(stream, share_id, job_id, wait_scope, extranonce,
                               extranonce_size, nonce, graffiti) ==
           stratum::capnp::ShareStatus::ACCEPTED);
}

} // anonymous namespace

void test_router_priority_e2e() {
    std::cout << "[RUN] test_router_priority_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t primary_port = 29770;
    const uint16_t backup_port = 29771;
    const uint16_t downstream_port = 29772;

    stratum_local::StratumTcpServer primary_server(primary_port);
    const std::vector<uint8_t> upstream_graffiti = {
        '/', 's', 'e', 'r', 'v', 'e', 'r', '/'
    };
    primary_server.setCurrentJob(makeJobBuffer(
        make_job_bytes(101, 312500000ULL, 0x11, 840001, upstream_graffiti, 32)));
    primary_server.setVardiffEngine(make_easy_vardiff());
    int primary_share_count = 0;
    std::vector<uint8_t> primary_received_extranonce;
    primary_server.setAsyncShareCallback([&primary_share_count, &primary_received_extranonce](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        ++primary_share_count;
        assert(share.getJobId() == 101);
        if (share.hasMinerExtranonce()) {
            auto extranonce = share.getMinerExtranonce();
            primary_received_extranonce.assign(extranonce.begin(), extranonce.end());
        }
        stratum_local::StratumTcpServer::ShareResult result;
        result.status = stratum::capnp::ShareStatus::ACCEPTED;
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(result);
    });

    auto primary_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", primary_port).wait(wait_scope);
    auto primary_receiver = primary_addr->listen();
    runServerAcceptLoop(*primary_receiver, primary_server).detach([](kj::Exception&&) {});

    stratum_local::StratumTcpServer backup_server(backup_port);
    backup_server.setCurrentJob(makeJobBuffer(make_job_bytes(202, 312500000ULL)));
    backup_server.setVardiffEngine(make_easy_vardiff());
    bool backup_share_received = false;
    backup_server.setAsyncShareCallback([&backup_share_received](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        backup_share_received = true;
        assert(share.getJobId() == 202 || share.getJobId() == 203);
        stratum_local::StratumTcpServer::ShareResult result;
        result.status = stratum::capnp::ShareStatus::ACCEPTED;
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(result);
    });

    auto backup_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", backup_port).wait(wait_scope);
    auto backup_receiver = backup_addr->listen();
    runServerAcceptLoop(*backup_receiver, backup_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {
        upstream("tcp://127.0.0.1:" + std::to_string(primary_port)),
        upstream("tcp://127.0.0.1:" + std::to_string(backup_port)),
    };
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(downstream_port))};
    config.mode = stratum_local::RouterMode::PRIORITY;
    config.graffiti = "/router/";

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&& e) {
        std::cerr << "Router start error: " << e.getDescription().cStr() << std::endl;
    });

    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->isUpstreamConnected(0));
    assert(router->isUpstreamConnected(1));
    assert(router->activeUpstreamIndex() == 0);

    auto client_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", downstream_port).wait(wait_scope);
    auto client = client_addr->connect().wait(wait_scope);
    InitialJob initial = register_miner(*client, "miner_01", 500000000000ULL, wait_scope);
    assert(std::string(initial.template_graffiti.begin(), initial.template_graffiti.end())
           == "/server//router/");
    std::cout << "  [PASS] Router graffiti appended after upstream template graffiti" << std::endl;

    submit_share(*client, 10, initial.job_id, wait_scope,
                 reinterpret_cast<const uint8_t*>("\x11\x22\x33"), 3, 0x02);
    assert(primary_share_count == 1);
    assert(primary_received_extranonce.size() == 5);
    assert(primary_received_extranonce[0] == 0x00);
    assert(primary_received_extranonce[1] == 0x00);
    assert(primary_received_extranonce[2] == 0x11);
    assert(primary_received_extranonce[3] == 0x22);
    assert(primary_received_extranonce[4] == 0x33);
    std::cout << "  [PASS] Primary upstream verified share with associative extranonce chaining" << std::endl;

    // Retransmissions are forwarded again; the upstream is expected to flag the
    // repeat, and the router keeps no filter for it.
    submit_share(*client, 13, initial.job_id, wait_scope,
                 reinterpret_cast<const uint8_t*>("\x11\x22\x33"), 3, 0x02);
    assert(primary_share_count == 2);
    submit_share(*client, 14, initial.job_id, wait_scope,
                 reinterpret_cast<const uint8_t*>("\x11\x22\x33"), 3, 0x03);
    assert(primary_share_count == 3);
    std::cout << "  [PASS] Retransmitted shares reach the upstream" << std::endl;

    primary_receiver = nullptr;
    primary_server.disconnectAllSessions();
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);

    auto [virtual_job_2, total_sats_2] = read_job(*client, wait_scope);
    assert(virtual_job_2 != initial.job_id);
    assert(total_sats_2 == 312500000ULL);
    std::cout << "  [PASS] Miner received failover job without reconnecting" << std::endl;

    submit_share(*client, 11, virtual_job_2, wait_scope,
                 reinterpret_cast<const uint8_t*>("\x55\x66\x77"), 3, 0x04);
    assert(backup_share_received);

    backup_share_received = false;
    backup_server.queueBroadcast(makeJobBuffer(make_job_bytes(203, 312500000ULL, 0x22)));
    backup_server.processPendingBroadcasts();
    auto [virtual_job_3, total_sats_3] = read_job(*client, wait_scope);
    assert(virtual_job_3 != virtual_job_2);
    assert(total_sats_3 == 312500000ULL);
    submit_share(*client, 12, virtual_job_3, wait_scope,
                 reinterpret_cast<const uint8_t*>("\x99\x88\x77"), 3, 0x05);
    assert(backup_share_received);
    std::cout << "  [PASS] Priority failover test completed successfully" << std::endl;

    router->stop();
}

void test_router_highest_reward_policy() {
    std::cout << "[RUN] test_router_highest_reward_policy..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t u1_port = 29773;
    const uint16_t u2_port = 29774;
    const uint16_t downstream_port = 29775;

    stratum_local::StratumTcpServer u1_server(u1_port);
    u1_server.setCurrentJob(makeJobBuffer(make_job_bytes(10, 314000000ULL, 0xaa)));
    u1_server.setVardiffEngine(make_easy_vardiff());
    auto u1_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", u1_port).wait(wait_scope);
    auto u1_receiver = u1_addr->listen();

    stratum_local::StratumTcpServer u2_server(u2_port);
    u2_server.setCurrentJob(makeJobBuffer(make_job_bytes(20, 325000000ULL, 0xaa)));
    u2_server.setVardiffEngine(make_easy_vardiff());
    bool u2_share_received = false;
    u2_server.setAsyncShareCallback([&u2_share_received](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        u2_share_received = true;
        assert(share.getJobId() == 20);
        stratum_local::StratumTcpServer::ShareResult result;
        result.status = stratum::capnp::ShareStatus::ACCEPTED;
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(result);
    });
    auto u2_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", u2_port).wait(wait_scope);
    auto u2_receiver = u2_addr->listen();

    runServerAcceptLoop(*u1_receiver, u1_server).detach([](kj::Exception&&) {});
    runServerAcceptLoop(*u2_receiver, u2_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {
        upstream("tcp://127.0.0.1:" + std::to_string(u1_port)),
        upstream("tcp://127.0.0.1:" + std::to_string(u2_port)),
    };
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(downstream_port))};
    config.mode = stratum_local::RouterMode::HIGHEST_REWARD;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&&) {});

    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->activeUpstreamIndex() == 1);
    std::cout << "  [PASS] Router selected the higher fee yield upstream" << std::endl;

    auto client_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", downstream_port).wait(wait_scope);
    auto client = client_addr->connect().wait(wait_scope);
    InitialJob initial = register_miner(*client, "miner_reward", 500000000000ULL, wait_scope);
    assert(initial.total_sats == 325000000ULL);

    submit_share(*client, 1, initial.job_id, wait_scope);
    assert(u2_share_received);

    u1_server.queueBroadcast(makeJobBuffer(make_job_bytes(11, 312500000ULL, 0xbb, 840002)));
    u1_server.processPendingBroadcasts();
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->activeUpstreamIndex() == 0);
    read_job(*client, wait_scope);

    u2_server.queueBroadcast(makeJobBuffer(make_job_bytes(21, 350000000ULL, 0xaa, 840001)));
    u2_server.processPendingBroadcasts();
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->activeUpstreamIndex() == 0);

    u2_server.queueBroadcast(makeJobBuffer(make_job_bytes(22, 360000000ULL, 0xcc, 840002)));
    u2_server.processPendingBroadcasts();
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->activeUpstreamIndex() == 0);

    u2_server.queueBroadcast(makeJobBuffer(make_job_bytes(23, 360000000ULL, 0xbb, 840002)));
    u2_server.processPendingBroadcasts();
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->activeUpstreamIndex() == 1);
    auto [job_id, total_sats] = read_job(*client, wait_scope);
    (void)job_id;
    assert(total_sats == 360000000ULL);
    std::cout << "  [PASS] Highest reward policy test completed successfully" << std::endl;

    router->stop();
}

void test_router_network_magic_mismatch_rejection() {
    std::cout << "[RUN] test_router_network_magic_mismatch_rejection..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t primary_port = 29790;
    const uint16_t backup_port = 29791;
    const uint16_t downstream_port = 29792;

    stratum_local::StratumTcpServer primary_server(primary_port);
    primary_server.setNetworkMagic(0xD9B4BEF9);
    primary_server.setCurrentJob(makeJobBuffer(make_job_bytes(101, 312500000ULL)));
    auto primary_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", primary_port).wait(wait_scope);
    auto primary_receiver = primary_addr->listen();
    runServerAcceptLoop(*primary_receiver, primary_server).detach([](kj::Exception&&) {});

    stratum_local::StratumTcpServer backup_server(backup_port);
    backup_server.setNetworkMagic(0x11223344);
    backup_server.setCurrentJob(makeJobBuffer(make_job_bytes(202, 312500000ULL)));
    auto backup_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", backup_port).wait(wait_scope);
    auto backup_receiver = backup_addr->listen();
    runServerAcceptLoop(*backup_receiver, backup_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {
        upstream("tcp://127.0.0.1:" + std::to_string(primary_port)),
        upstream("tcp://127.0.0.1:" + std::to_string(backup_port)),
    };
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(downstream_port))};
    config.mode = stratum_local::RouterMode::PRIORITY;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&&) {});

    io_context.provider->getTimer().afterDelay(150 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->isUpstreamConnected(0));
    assert(!router->isUpstreamConnected(1));
    std::cout << "  [PASS] Network magic mismatch across upstreams rejected" << std::endl;

    router->stop();
}

void test_router_weighted_rotation_e2e() {
    std::cout << "[RUN] test_router_weighted_rotation_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t p1_port = 29783;
    const uint16_t p2_port = 29784;
    const uint16_t router_port = 29785;

    stratum_local::StratumTcpServer p1_server(p1_port);
    p1_server.setCurrentJob(makeJobBuffer(make_job_bytes(1, 111000000ULL)));
    auto p1_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p1_port).wait(wait_scope);
    auto p1_receiver = p1_addr->listen();
    runServerAcceptLoop(*p1_receiver, p1_server).detach([](kj::Exception&&) {});

    stratum_local::StratumTcpServer p2_server(p2_port);
    p2_server.setCurrentJob(makeJobBuffer(make_job_bytes(2, 222000000ULL)));
    auto p2_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p2_port).wait(wait_scope);
    auto p2_receiver = p2_addr->listen();
    runServerAcceptLoop(*p2_receiver, p2_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {
        upstream("tcp://127.0.0.1:" + std::to_string(p1_port), 3.0),
        upstream("tcp://127.0.0.1:" + std::to_string(p2_port), 1.0),
    };
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(router_port))};
    config.mode = stratum_local::RouterMode::WEIGHTED;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);

    auto client_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", router_port).wait(wait_scope);

    std::vector<kj::Own<kj::AsyncIoStream>> miners;
    std::vector<InitialJob> initial_jobs;
    for (int i = 0; i < 4; ++i) {
        auto miner = client_addr->connect().wait(wait_scope);
        initial_jobs.push_back(register_miner(*miner, "worker_" + std::to_string(i),
                                              100000000000ULL, wait_scope));
        miners.push_back(kj::mv(miner));
    }

    // Every client must receive the same active job at any instant.
    size_t initial_active = router->activeUpstreamIndex();
    uint64_t initial_total = initial_jobs[0].total_sats;
    assert(initial_total == 111000000ULL || initial_total == 222000000ULL);
    for (const auto& job : initial_jobs) {
        assert(job.total_sats == initial_total);
        assert(job.job_id == initial_jobs[0].job_id);
    }
    assert(router->activeWorkersOnUpstream(initial_active) == 4);
    assert(router->activeWorkersOnUpstream(1 - initial_active) == 0);

    // The share interval scales to the smallest upstream's share of the split:
    // 10 s base * min_weight / total_weight, independent of the active one.
    assert(router->vardiffConfig().target_share_interval_s == 2.5);

    // Without delivered work every deficit is zero, so the forced rotations
    // alternate on the lowest-index tie-break.
    int selected_0 = 0;
    int selected_1 = 0;
    for (int tick = 0; tick < 8; ++tick) {
        size_t before = router->activeUpstreamIndex();
        router->rotateWeighted();
        size_t active = router->activeUpstreamIndex();
        assert(active == 0 || active == 1);
        assert(active != before);

        if (active == 0) {
            ++selected_0;
        } else {
            ++selected_1;
        }

        assert(router->activeWorkersOnUpstream(active) == 4);
        assert(router->activeWorkersOnUpstream(1 - active) == 0);
        assert(router->allocatedHashrateOnUpstream(active) == 400000000000ULL);
        assert(router->allocatedHashrateOnUpstream(1 - active) == 0);
        assert(router->vardiffConfig().target_share_interval_s == 2.5);

        if (active != before) {
            uint64_t expected_total = active == 0 ? 111000000ULL : 222000000ULL;
            std::vector<std::pair<uint32_t, uint64_t>> moved_jobs;
            for (auto& miner : miners) {
                moved_jobs.push_back(read_job(*miner, wait_scope));
            }
            for (const auto& [job_id, total_sats] : moved_jobs) {
                assert(total_sats == expected_total);
                assert(job_id == moved_jobs[0].first);
            }
        }
    }

    assert(selected_0 == 4);
    assert(selected_1 == 4);
    std::cout << "  [PASS] Weighted rotation multicast the same job and moved the whole fleet" << std::endl;

    router->stop();
}

void test_router_deficit_rotation_e2e() {
    std::cout << "[RUN] test_router_deficit_rotation_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t p1_port = 29803;
    const uint16_t p2_port = 29804;
    const uint16_t router_port = 29805;

    stratum_local::StratumTcpServer p1_server(p1_port);
    p1_server.setCurrentJob(makeJobBuffer(make_job_bytes(1, 111000000ULL)));
    auto p1_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p1_port).wait(wait_scope);
    auto p1_receiver = p1_addr->listen();
    runServerAcceptLoop(*p1_receiver, p1_server).detach([](kj::Exception&&) {});

    stratum_local::StratumTcpServer p2_server(p2_port);
    p2_server.setCurrentJob(makeJobBuffer(make_job_bytes(2, 222000000ULL)));
    auto p2_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p2_port).wait(wait_scope);
    auto p2_receiver = p2_addr->listen();
    runServerAcceptLoop(*p2_receiver, p2_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {
        upstream("tcp://127.0.0.1:" + std::to_string(p1_port), 3.0),
        upstream("tcp://127.0.0.1:" + std::to_string(p2_port), 1.0),
    };
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(router_port))};
    config.mode = stratum_local::RouterMode::WEIGHTED;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);

    auto client_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", router_port).wait(wait_scope);
    auto miner = client_addr->connect().wait(wait_scope);
    InitialJob initial = register_miner(*miner, "worker", 4294967296ULL, wait_scope);
    assert(initial.total_sats == 111000000ULL);
    assert(router->activeUpstreamIndex() == 0);
    assert(router->upstreamDeficit(0) == 0.0);
    assert(router->upstreamDeficit(1) == 0.0);

    // A fresh job on an upstream with no deficit does not move the fleet.
    p2_server.queueBroadcast(makeJobBuffer(make_job_bytes(3, 222000000ULL)));
    p2_server.processPendingBroadcasts();
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->activeUpstreamIndex() == 0);

    // Work delivered to upstream 0 creates a deficit on upstream 1. Its cached
    // job is still fresh, so the next share moves the fleet.
    router->recordWeightedWork(1.0, 0);
    assert(router->activeUpstreamIndex() == 1);
    auto [switched_id, switched_total] = read_job(*miner, wait_scope);
    assert(switched_total == 222000000ULL);

    // Publishing cleared freshness, so work alone cannot switch straight back.
    router->recordWeightedWork(1.0, 1);
    assert(router->activeUpstreamIndex() == 1);
    assert(router->upstreamDeficit(0) == 0.5);
    assert(router->upstreamDeficit(1) == -0.5);

    // A new job on the owed upstream switches the fleet without a share.
    p1_server.queueBroadcast(makeJobBuffer(make_job_bytes(4, 111000000ULL)));
    p1_server.processPendingBroadcasts();
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->activeUpstreamIndex() == 0);
    auto [back_id, back_total] = read_job(*miner, wait_scope);
    assert(back_total == 111000000ULL);
    assert(back_id != switched_id);

    std::cout << "  [PASS] Owed upstreams receive the fleet on fresh jobs and shares" << std::endl;

    router->stop();
}

void test_router_weighted_work_ratio_e2e() {
    std::cout << "[RUN] test_router_weighted_work_ratio_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t p1_port = 29813;
    const uint16_t p2_port = 29814;
    const uint16_t router_port = 29815;

    stratum_local::StratumTcpServer p1_server(p1_port);
    p1_server.setCurrentJob(makeJobBuffer(make_job_bytes(1, 111000000ULL)));
    auto p1_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p1_port).wait(wait_scope);
    auto p1_receiver = p1_addr->listen();
    runServerAcceptLoop(*p1_receiver, p1_server).detach([](kj::Exception&&) {});

    stratum_local::StratumTcpServer p2_server(p2_port);
    p2_server.setCurrentJob(makeJobBuffer(make_job_bytes(2, 222000000ULL)));
    auto p2_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p2_port).wait(wait_scope);
    auto p2_receiver = p2_addr->listen();
    runServerAcceptLoop(*p2_receiver, p2_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {
        upstream("tcp://127.0.0.1:" + std::to_string(p1_port), 3.0),
        upstream("tcp://127.0.0.1:" + std::to_string(p2_port), 1.0),
    };
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(router_port))};
    config.mode = stratum_local::RouterMode::WEIGHTED;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);

    // Replay the live rule without jobs: after each unit of work, switch only
    // when the idle upstream is genuinely owed. A 3:1 split must deliver three
    // times the work to upstream 0.
    auto start = std::chrono::steady_clock::now();
    size_t delivered[2] = {0, 0};
    for (int i = 0; i < 400; ++i) {
        size_t active = router->activeUpstreamIndex();
        ++delivered[active];
        router->recordWeightedWork(1.0, active, start + std::chrono::seconds(i * 10));
        size_t other = 1 - active;
        if (router->upstreamDeficit(other) > router->upstreamDeficit(active)) {
            router->rotateWeighted();
        }
    }

    std::cout << "  delivered " << delivered[0] << "/" << delivered[1] << std::endl;
    assert(delivered[0] > 285 && delivered[0] < 315);
    assert(delivered[0] + delivered[1] == 400);
    std::cout << "  [PASS] Delivered work follows the 3:1 weight ratio" << std::endl;

    router->stop();
}

void test_router_weighted_catch_up_cap_e2e() {
    std::cout << "[RUN] test_router_weighted_catch_up_cap_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t router_port = 29816;

    stratum_local::RouterConfig config;
    config.upstreams = {
        upstream("tcp://127.0.0.1:29817"),
        upstream("tcp://127.0.0.1:29818"),
        upstream("tcp://127.0.0.1:29819"),
    };
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(router_port))};
    config.mode = stratum_local::RouterMode::WEIGHTED;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(wait_scope);

    auto t0 = std::chrono::steady_clock::now();
    router->recordWeightedWork(300.0, 1, t0);
    router->recordWeightedWork(300.0, 2, t0);
    // Within a second the cap is far above the owed share, so it does not clip.
    assert(std::fabs(router->upstreamDeficit(0) - 200.0) < 0.01);

    // An hour later the mean rate bounds catch-up to ten minutes of fleet work,
    // so a long outage cannot hand one upstream an hour-long turn.
    router->recordWeightedWork(1.0, 1, t0 + std::chrono::hours(1));
    double owed = router->upstreamDeficit(0);
    double idle = router->upstreamDeficit(1);
    assert(owed > 99.0 && owed < 101.0);
    assert(idle > -101.0 && idle < -99.0);
    std::cout << "  [PASS] Catch-up is capped at ten minutes of mean fleet work" << std::endl;

    router->stop();
}

void test_router_closed_job_scriptsig_length_e2e() {
    std::cout << "[RUN] test_router_closed_job_scriptsig_length_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t upstream_port = 29820;
    const uint16_t router_port = 29821;

    stratum_local::StratumTcpServer upstream_server(upstream_port);
    upstream_server.setCurrentJob(makeJobBuffer(make_job_bytes(1, 111000000ULL)));
    upstream_server.setVardiffEngine(make_easy_vardiff());
    int forwarded = 0;
    upstream_server.setAsyncShareCallback([&forwarded](
        const stratum::capnp::SubmitShare::Reader&,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        ++forwarded;
        stratum_local::StratumTcpServer::ShareResult result;
        result.status = stratum::capnp::ShareStatus::ACCEPTED;
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(result);
    });
    auto upstream_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", upstream_port).wait(wait_scope);
    auto upstream_receiver = upstream_addr->listen();
    runServerAcceptLoop(*upstream_receiver, upstream_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {upstream("tcp://127.0.0.1:" + std::to_string(upstream_port))};
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(router_port))};
    config.mode = stratum_local::RouterMode::WEIGHTED;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);

    auto client_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", router_port).wait(wait_scope);
    auto miner = client_addr->connect().wait(wait_scope);
    InitialJob initial = register_miner(*miner, "worker", 500000000000ULL, wait_scope);

    // A closed job asks for the exact pool scriptSig length, which the router
    // extends with the upstream and session extranonces. Leave room for a
    // 4-byte miner extranonce and nothing else. The client only learns its
    // session extranonce from the register response, so the job is sent after.
    auto head = stratum_local::encode_bip34_height(840001);
    head.push_back(0x42);
    uint16_t exact_len = static_cast<uint16_t>(
        head.size() + 1 + initial.session_extranonce.size() + 4);
    upstream_server.queueBroadcast(makeJobBuffer(
        make_job_bytes(2, 111000000ULL, 0x11, 840001, {}, 0, exact_len)));
    upstream_server.processPendingBroadcasts();
    auto [job_id, total] = read_job(*miner, wait_scope);
    assert(total == 111000000ULL);

    std::vector<uint8_t> full_en = initial.session_extranonce;
    full_en.insert(full_en.end(), {0x11, 0x22, 0x33, 0x44});
    assert(submit_share_status(*miner, 20, job_id, wait_scope, full_en.data(),
                               full_en.size(), 0x02) ==
           stratum::capnp::ShareStatus::ACCEPTED);
    assert(forwarded == 1);

    // One extra graffiti byte overruns the pool's fixed scriptSig.
    const uint8_t one = '/';
    assert(submit_share_status(*miner, 21, job_id, wait_scope, full_en.data(),
                               full_en.size(), 0x03, std::span<const uint8_t>(&one, 1)) ==
           stratum::capnp::ShareStatus::REJECTED);
    assert(forwarded == 1);

    // Graffiti fits when it covers an extranonce byte.
    full_en.pop_back();
    assert(submit_share_status(*miner, 22, job_id, wait_scope, full_en.data(),
                               full_en.size(), 0x04, std::span<const uint8_t>(&one, 1)) ==
           stratum::capnp::ShareStatus::ACCEPTED);
    assert(forwarded == 2);
    std::cout << "  [PASS] Closed-job scriptSig length is enforced across graffiti" << std::endl;

    router->stop();
}

void test_router_weighted_mid_session_failover_e2e() {
    std::cout << "[RUN] test_router_weighted_mid_session_failover_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t p1_port = 29793;
    const uint16_t p2_port = 29794;
    const uint16_t router_port = 29795;

    stratum_local::StratumTcpServer p1_server(p1_port);
    p1_server.setCurrentJob(makeJobBuffer(make_job_bytes(1, 111000000ULL, 0x11)));
    auto p1_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p1_port).wait(wait_scope);
    auto p1_receiver = p1_addr->listen();
    runServerAcceptLoop(*p1_receiver, p1_server).detach([](kj::Exception&&) {});

    stratum_local::StratumTcpServer p2_server(p2_port);
    p2_server.setCurrentJob(makeJobBuffer(make_job_bytes(2, 222000000ULL, 0x22)));
    bool p2_share_received = false;
    p2_server.setAsyncShareCallback([&p2_share_received](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {
        p2_share_received = true;
        assert(share.getJobId() == 2);
        stratum_local::StratumTcpServer::ShareResult result;
        result.status = stratum::capnp::ShareStatus::ACCEPTED;
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(result);
    });
    auto p2_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", p2_port).wait(wait_scope);
    auto p2_receiver = p2_addr->listen();
    runServerAcceptLoop(*p2_receiver, p2_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {
        upstream("tcp://127.0.0.1:" + std::to_string(p1_port), 1.0),
        upstream("tcp://127.0.0.1:" + std::to_string(p2_port), 1.0),
    };
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(router_port))};
    config.mode = stratum_local::RouterMode::WEIGHTED;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);

    auto client_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", router_port).wait(wait_scope);

    auto miner_a = client_addr->connect().wait(wait_scope);
    InitialJob job_a = register_miner(*miner_a, "worker_a", 100000000000ULL, wait_scope);
    assert(job_a.total_sats == 111000000ULL);

    auto miner_b = client_addr->connect().wait(wait_scope);
    InitialJob job_b = register_miner(*miner_b, "worker_b", 100000000000ULL, wait_scope);
    assert(job_b.total_sats == 111000000ULL);
    assert(job_b.job_id == job_a.job_id);

    assert(router->activeWorkersOnUpstream(0) == 2);
    assert(router->activeWorkersOnUpstream(1) == 0);
    assert(router->allocatedHashrateOnUpstream(0) == 200000000000ULL);
    assert(router->allocatedHashrateOnUpstream(1) == 0);

    p1_receiver = nullptr;
    p1_server.disconnectAllSessions();
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);

    auto [moved_job_id, moved_total_sats] = read_job(*miner_a, wait_scope);
    auto [moved_job_id_b, moved_total_sats_b] = read_job(*miner_b, wait_scope);
    assert(moved_job_id != job_a.job_id);
    assert(moved_job_id_b == moved_job_id);
    assert(moved_total_sats == 222000000ULL);
    assert(moved_total_sats_b == 222000000ULL);
    assert(router->activeWorkersOnUpstream(0) == 0);
    assert(router->activeWorkersOnUpstream(1) == 2);
    assert(router->allocatedHashrateOnUpstream(0) == 0);
    assert(router->allocatedHashrateOnUpstream(1) == 200000000000ULL);

    submit_share(*miner_a, 20, moved_job_id, wait_scope,
                 reinterpret_cast<const uint8_t*>("\x01\x02\x03"), 3, 0x07);
    assert(p2_share_received);
    std::cout << "  [PASS] Weighted fleet moved to the backup upstream on disconnect" << std::endl;

    router->stop();
}

void test_router_weight_request_aggregation_e2e() {
    std::cout << "[RUN] test_router_weight_request_aggregation_e2e..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t upstream_port = 29830;
    const uint16_t router_port = 29831;

    stratum_local::StratumTcpServer upstream_server(upstream_port);
    upstream_server.setCurrentJob(makeJobBuffer(make_job_bytes(1, 111000000ULL, 0x11)));
    std::vector<uint32_t> forwarded;
    upstream_server.setWeightRequestCallback(
        [&forwarded](uint32_t, uint32_t total_wu) { forwarded.push_back(total_wu); });

    auto upstream_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", upstream_port).wait(wait_scope);
    auto upstream_receiver = upstream_addr->listen();
    runServerAcceptLoop(*upstream_receiver, upstream_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {upstream("tcp://127.0.0.1:" + std::to_string(upstream_port))};
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(router_port))};
    config.mode = stratum_local::RouterMode::PRIORITY;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->isUpstreamConnected(0));

    auto client_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", router_port).wait(wait_scope);
    auto miner_a = client_addr->connect().wait(wait_scope);
    register_miner(*miner_a, "worker_a", 100000000000ULL, wait_scope);
    auto miner_b = client_addr->connect().wait(wait_scope);
    register_miner(*miner_b, "worker_b", 100000000000ULL, wait_scope);

    auto wait_for_demands = [&](size_t count) {
        for (int i = 0; i < 200 && forwarded.size() < count; ++i) {
            io_context.provider->getTimer().afterDelay(5 * kj::MILLISECONDS).wait(wait_scope);
        }
        assert(forwarded.size() == count);
    };

    // Registration already delivered the cached job; broadcast a fresh one so
    // both sessions share a job the test can measure.
    upstream_server.queueBroadcast(makeJobBuffer(make_job_bytes(2, 111000000ULL, 0x11)));
    upstream_server.processPendingBroadcasts();
    ReceivedJob job = read_job_with_base(*miner_a, wait_scope);
    ReceivedJob job_b = read_job_with_base(*miner_b, wait_scope);
    assert(job.job_id != 0);
    assert(job_b.job_id == job.job_id);
    assert(job_b.base_wu == job.base_wu);
    // The session's own base plus the miner hole is what a lone report adds up to.
    const uint32_t hole = stratum_local::kMinerSubmissionReserveWu +
                          stratum_local::kDustPayoutOutputWu;

    send_weight_request(*miner_a, job.base_wu + 2000, wait_scope);
    wait_for_demands(1);
    assert(forwarded[0] == job.base_wu + 2000 + hole);

    // A second session's demand extends the shared base by its own delta.
    send_weight_request(*miner_b, job.base_wu + 7000, wait_scope);
    wait_for_demands(2);
    assert(forwarded[1] == job.base_wu + 2000 + 7000 + hole);

    // Repeating an unchanged total stays inside the 1000 WU step.
    send_weight_request(*miner_a, job.base_wu + 2000, wait_scope);
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);
    assert(forwarded.size() == 2);

    // A rising total re-forwards the full aggregate.
    send_weight_request(*miner_a, job.base_wu + 6000, wait_scope);
    wait_for_demands(3);
    assert(forwarded[2] == job.base_wu + 6000 + 7000 + hole);

    // A new job resets the forwarding baseline, so the next report goes out even
    // though its total sits below the previous one.
    upstream_server.queueBroadcast(makeJobBuffer(make_job_bytes(3, 111000000ULL, 0x11)));
    upstream_server.processPendingBroadcasts();
    ReceivedJob next_job = read_job_with_base(*miner_a, wait_scope);
    ReceivedJob next_job_b = read_job_with_base(*miner_b, wait_scope);
    assert(next_job.job_id != job.job_id);
    assert(next_job_b.job_id == next_job.job_id);

    send_weight_request(*miner_a, next_job.base_wu + 1000, wait_scope);
    wait_for_demands(4);
    assert(forwarded[3] == next_job.base_wu + 1000 + 7000 + hole);
    std::cout << "  [PASS] Weight demand is aggregated per upstream and re-based per job"
              << std::endl;

    router->stop();
}

double read_target_diff(kj::AsyncIoStream& stream, kj::WaitScope& wait_scope) {
    auto words = readFrame(stream).wait(wait_scope);
    capnp::FlatArrayMessageReader reader(words);
    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
    assert(msg.isSetTarget());
    auto target_reader = msg.getSetTarget().getTarget();
    assert(target_reader.size() == 32);
    std::array<uint8_t, 32> target{};
    std::memcpy(target.data(), target_reader.begin(), 32);
    return stratum_local::difficulty_from_target(target);
}

double register_zero_nominal(kj::AsyncIoStream& stream, const std::string& identity,
                             kj::WaitScope& wait_scope) {
    ::capnp::MallocMessageBuilder reg_builder;
    auto root = reg_builder.initRoot<stratum::capnp::StratumMessage>();
    auto req = root.initRegisterRequest();
    req.setUserIdentity(identity);
    req.setNominalHashRate(0);
    writeFrame(stream, reg_builder).wait(wait_scope);

    auto reg_words = readFrame(stream).wait(wait_scope);
    capnp::FlatArrayMessageReader reg_reader(reg_words);
    assert(reg_reader.getRoot<stratum::capnp::StratumMessage>().isRegisterResponse());

    double diff = read_target_diff(stream, wait_scope);
    auto job_words = readFrame(stream).wait(wait_scope);
    capnp::FlatArrayMessageReader job_reader(job_words);
    assert(job_reader.getRoot<stratum::capnp::StratumMessage>().isMiningJob());
    return diff;
}

void test_router_downstream_floor_from_upstream_target() {
    std::cout << "[RUN] test_router_downstream_floor_from_upstream_target..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& wait_scope = io_context.waitScope;

    const uint16_t upstream_port = 29790;
    const uint16_t downstream_port = 29791;

    stratum_local::StratumTcpServer upstream_server(upstream_port);
    upstream_server.setCurrentJob(makeJobBuffer(make_job_bytes(301, 312500000ULL)));
    upstream_server.setVardiffEngine(make_easy_vardiff());

    auto upstream_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", upstream_port).wait(wait_scope);
    auto upstream_receiver = upstream_addr->listen();
    runServerAcceptLoop(*upstream_receiver, upstream_server).detach([](kj::Exception&&) {});

    stratum_local::RouterConfig config;
    config.upstreams = {upstream("tcp://127.0.0.1:" + std::to_string(upstream_port))};
    config.listen_endpoints = {stratum_local::Endpoint::parse(
        "tcp://127.0.0.1:" + std::to_string(downstream_port))};
    config.mode = stratum_local::RouterMode::PRIORITY;

    auto router = std::make_unique<stratum_local::StratumRouter>(io_context, config);
    router->start().detach([](kj::Exception&& e) {
        std::cerr << "Router start error: " << e.getDescription().cStr() << std::endl;
    });

    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);
    assert(router->isUpstreamConnected(0));

    const double floor_diff = 1e-9;
    upstream_server.setTargetForAll(
        floor_diff, stratum_local::target_from_difficulty(floor_diff));
    upstream_server.processPendingBroadcasts();
    io_context.provider->getTimer().afterDelay(100 * kj::MILLISECONDS).wait(wait_scope);

    auto client_addr = io_context.provider->getNetwork()
        .parseAddress("127.0.0.1", downstream_port).wait(wait_scope);

    // A pool registers with zero nominal; without the upstream floor it would be
    // sent the default diff 1 and every forwarded share would be rejected.
    auto pool = client_addr->connect().wait(wait_scope);
    double first_diff = register_zero_nominal(*pool, "pool_01", wait_scope);
    assert(std::fabs(first_diff - floor_diff) / floor_diff < 0.01);

    // Later zero-nominal sessions must receive the floor at registration too.
    auto pool2 = client_addr->connect().wait(wait_scope);
    double second_diff = register_zero_nominal(*pool2, "pool_02", wait_scope);
    assert(std::fabs(second_diff - floor_diff) / floor_diff < 0.01);

    std::cout << "  [PASS] Downstream sessions received the upstream target floor"
              << std::endl;
    router->stop();
}

int main() {
    test_router_priority_e2e();
    test_router_highest_reward_policy();
    test_router_network_magic_mismatch_rejection();
    test_router_weighted_rotation_e2e();
    test_router_deficit_rotation_e2e();
    test_router_weighted_work_ratio_e2e();
    test_router_weighted_catch_up_cap_e2e();
    test_router_closed_job_scriptsig_length_e2e();
    test_router_weighted_mid_session_failover_e2e();
    test_router_weight_request_aggregation_e2e();
    test_router_downstream_floor_from_upstream_target();
    std::cout << "\n>>> ALL ROUTER TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
