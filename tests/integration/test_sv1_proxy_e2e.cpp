#include "stratum-local/sv1_downstream.h"
#include "stratum-local/sv1_upstream.h"
#include "stratum-local/sv1_protocol.h"
#include "stratum-local/coinbase_splitter.h"
#include "stratum-local/prefix_slicer.h"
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

kj::Promise<std::string> readLine(kj::AsyncInputStream& stream, std::string& buffer) {
    auto pos = buffer.find('\n');
    if (pos != std::string::npos) {
        std::string line = buffer.substr(0, pos);
        buffer.erase(0, pos + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return kj::Promise<std::string>(std::move(line));
    }
    auto temp = kj::heapArray<uint8_t>(256);
    auto slice = temp.asPtr();
    return stream.read(slice.begin(), 1, slice.size()).then([&stream, &buffer, temp = kj::mv(temp)](size_t amount) mutable -> kj::Promise<std::string> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Stream disconnected before newline");
        }
        buffer.append(reinterpret_cast<const char*>(temp.begin()), amount);
        return readLine(stream, buffer);
    });
}

kj::Promise<void> writeLine(kj::AsyncOutputStream& stream, const std::string& line) {
    std::string data = line + "\n";
    auto arr = kj::heapArray<uint8_t>(data.size());
    std::memcpy(arr.begin(), data.data(), data.size());
    auto slice = arr.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(arr));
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

std::vector<uint8_t> make_dummy_job_bytes(uint32_t job_id) {
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto job = root.initMiningJob();

    job.setJobId(job_id);
    job.setHeight(840001);
    job.setVersion(0x20000000);
    std::array<uint8_t, 32> prevhash{};
    prevhash.fill(0x11);
    job.setPrevHash(capnp::Data::Reader(prevhash.data(), 32));
    job.setNbits(0x1d00ffff);
    job.setNtime(1700000000);
    job.setCoinbaseVersion(2);
    job.setCoinbaseSequence(0xfffffffe);
    job.setCoinbaseLockTime(840000);

    auto head = stratum_local::encode_bip34_height(840001);
    head.push_back(0x42);
    job.setScriptSigHead(capnp::Data::Reader(head.data(), head.size()));
    std::vector<uint8_t> tail = {0xaa, 0xbb};
    job.setScriptSigTail(capnp::Data::Reader(tail.data(), tail.size()));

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
    job.setTxCount(1);

    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    return std::vector<uint8_t>(bytes.begin(), bytes.end());
}

} // anonymous namespace

// =============================================================================
// Test 1: Mode A (Downstream SV1 ASIC Gateway)
// Upstream: StratumTcpServer (stratum-local)
// Proxy: Sv1DownstreamGateway
// Downstream: SV1 Client (mining.subscribe -> mining.authorize -> mining.notify -> mining.submit)
// =============================================================================
void test_sv1_downstream_gateway_e2e() {
    std::cout << "[RUN] test_sv1_downstream_gateway_e2e (Mode A)..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t upstream_port = 29550;
    const uint16_t sv1_listen_port = 29551;

    // 1. Setup upstream Stratum Local server
    stratum_local::StratumTcpServer upstream_server(upstream_port);
    upstream_server.setCurrentJob(make_dummy_job_bytes(101));

    bool share_received = false;
    upstream_server.setAsyncShareCallback([&share_received](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<stratum_local::ClientSession>) -> kj::Promise<stratum_local::StratumTcpServer::ShareResult> {

        share_received = true;
        assert(share.getJobId() == 101);
        assert(share.getNonce() == 0x00000002);

        stratum_local::StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::ACCEPTED;
        res.reason = "";
        return kj::Promise<stratum_local::StratumTcpServer::ShareResult>(res);
    });

    auto upstream_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", upstream_port).wait(waitScope);
    auto upstream_receiver = upstream_addr->listen();

    struct ServerLoop {
        static kj::Promise<void> loop(stratum_local::StratumTcpServer& s, kj::ConnectionReceiver& r) {
            return r.accept().then([&s, &r](kj::Own<kj::AsyncIoStream> stream) {
                s.acceptSession(kj::mv(stream)).detach([](kj::Exception&&) {});
                return loop(s, r);
            });
        }
    };
    ServerLoop::loop(upstream_server, *upstream_receiver).detach([](kj::Exception&&) {});

    // 2. Start proxy in Mode A
    stratum_local::Sv1DownstreamConfig config;
    config.upstream_host = "127.0.0.1";
    config.upstream_port = upstream_port;
    config.listen_host = "127.0.0.1";
    config.listen_port = sv1_listen_port;
    config.extranonce2_size = 2;
    config.initial_difficulty = 1.0;

    auto gateway = std::make_unique<stratum_local::Sv1DownstreamGateway>(io_context, config);
    gateway->start().detach([](kj::Exception&& e) {
        std::cerr << "Gateway start error: " << e.getDescription().cStr() << std::endl;
    });

    // Allow gateway to connect upstream and bind port
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(waitScope);

    // 3. Connect downstream SV1 client
    auto client_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", sv1_listen_port).wait(waitScope);
    auto client_stream = client_addr->connect().wait(waitScope);
    std::string client_buf;

    // A0. Send mining.configure (BIP 320 version rolling)
    writeLine(*client_stream, R"({"id": 1, "method": "mining.configure", "params": [["version-rolling"], {"version-rolling.mask": "ffffffff"}]})").wait(waitScope);
    std::string cfg_resp = readLine(*client_stream, client_buf).wait(waitScope);
    assert(cfg_resp.find("\"version-rolling\":true") != std::string::npos);
    assert(cfg_resp.find("\"version-rolling.mask\":\"1fffe000\"") != std::string::npos);
    std::cout << "  [PASS] SV1 mining.configure acknowledged: " << cfg_resp << std::endl;

    // A. Send mining.subscribe
    writeLine(*client_stream, R"({"id": 2, "method": "mining.subscribe", "params": ["cgminer/4.10.0"]})").wait(waitScope);
    std::string sub_resp = readLine(*client_stream, client_buf).wait(waitScope);
    assert(sub_resp.find("\"result\":") != std::string::npos);
    assert(sub_resp.find("\"error\":null") != std::string::npos || sub_resp.find("\"error\": null") != std::string::npos);
    std::cout << "  [PASS] SV1 mining.subscribe acknowledged: " << sub_resp << std::endl;

    // B. Send mining.authorize
    writeLine(*client_stream, R"({"id": 3, "method": "mining.authorize", "params": ["antminer_1", "x"]})").wait(waitScope);
    std::string auth_resp = readLine(*client_stream, client_buf).wait(waitScope);
    assert(auth_resp.find("\"result\":true") != std::string::npos || auth_resp.find("\"result\": true") != std::string::npos);
    std::cout << "  [PASS] SV1 mining.authorize accepted: " << auth_resp << std::endl;

    // C. Read downstream difficulty & notify
    bool got_notify = false;
    std::string job_id_hex;
    std::string ntime_hex;
    std::string coinb1_hex, coinb2_hex;

    for (int i = 0; i < 5; ++i) {
        std::string line = readLine(*client_stream, client_buf).wait(waitScope);
        stratum_local::Sv1Message msg;
        if (stratum_local::Sv1Protocol::parse_line(line, msg)) {
            if (msg.method == stratum_local::Sv1Method::SET_DIFFICULTY) {
                std::cout << "  [PASS] SV1 received mining.set_difficulty: " << line << std::endl;
            } else if (msg.method == stratum_local::Sv1Method::NOTIFY) {
                std::cout << "  [PASS] SV1 received mining.notify: " << line << std::endl;
                assert(msg.params.size() >= 9);
                job_id_hex = msg.params[0];
                coinb1_hex = msg.params[2];
                coinb2_hex = msg.params[3];
                ntime_hex = msg.params[7];
                got_notify = true;
                break;
            }
        }
    }
    assert(got_notify);

    // Verify coinbase scriptSig length consistency
    auto cb1_bytes = stratum_local::from_hex(coinb1_hex);
    auto cb2_bytes = stratum_local::from_hex(coinb2_hex);
    assert(cb1_bytes.size() >= 42);
    uint8_t declared_scriptsig_len = cb1_bytes[41];
    auto assembled_cb = stratum_local::CoinbaseSplitter::assemble_coinbase_from_coinb(
        cb1_bytes, std::vector<uint8_t>{0x00, 0x00}, std::vector<uint8_t>{0x00, 0x01}, cb2_bytes);
    // Byte 41 is scriptSig length; sequence number (0xFFFFFFFE) must immediately follow scriptSig
    size_t seq_offset = 42 + declared_scriptsig_len;
    assert(assembled_cb.size() > seq_offset + 4);
    uint32_t seq = static_cast<uint32_t>(assembled_cb[seq_offset]) |
                   (static_cast<uint32_t>(assembled_cb[seq_offset + 1]) << 8) |
                   (static_cast<uint32_t>(assembled_cb[seq_offset + 2]) << 16) |
                   (static_cast<uint32_t>(assembled_cb[seq_offset + 3]) << 24);
    assert(seq == 0xFFFFFFFE);

    // D. Submit a share from downstream SV1 client
    std::string submit_req = R"({"id": 4, "method": "mining.submit", "params": ["antminer_1", ")" + job_id_hex + R"(", "0001", ")" + ntime_hex + R"(", "00000002"]})";
    writeLine(*client_stream, submit_req).wait(waitScope);

    std::string submit_resp = readLine(*client_stream, client_buf).wait(waitScope);
    std::cout << "  [PASS] SV1 received mining.submit response: " << submit_resp << std::endl;
    assert(submit_resp.find("\"result\":true") != std::string::npos || submit_resp.find("\"result\": true") != std::string::npos);
    assert(share_received);

    gateway->stop();
    std::cout << "  [PASS] Mode A Downstream Gateway test completed successfully!" << std::endl;
}

// =============================================================================
// Test 2: Mode B (Upstream SV1 Pool Bridge)
// Upstream: Mock SV1 Pool Server
// Proxy: Sv1UpstreamBridge
// Downstream: Stratum Local framed client (RegisterRequest -> SetTarget -> MiningJob -> SubmitShare)
// =============================================================================
void test_sv1_upstream_bridge_e2e() {
    std::cout << "[RUN] test_sv1_upstream_bridge_e2e (Mode B)..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t pool_port = 29552;
    const uint16_t local_listen_port = 29553;

    // 1. Setup mock upstream SV1 pool listener
    auto pool_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", pool_port).wait(waitScope);
    auto pool_receiver = pool_addr->listen();

    // 2. Start proxy bridge
    stratum_local::Sv1UpstreamConfig config;
    config.pool_host = "127.0.0.1";
    config.pool_port = pool_port;
    config.user = "pool_worker";
    config.pass = "x";
    config.listen_host = "127.0.0.1";
    config.listen_port = local_listen_port;

    auto bridge = std::make_unique<stratum_local::Sv1UpstreamBridge>(io_context, config);
    bridge->start().detach([](kj::Exception&& e) {
        std::cerr << "Bridge start error: " << e.getDescription().cStr() << std::endl;
    });

    // Mock Pool accepts bridge connection
    auto pool_stream = pool_receiver->accept().wait(waitScope);
    std::string pool_buf;

    // A. Read mining.subscribe from bridge
    std::string sub_line = readLine(*pool_stream, pool_buf).wait(waitScope);
    assert(sub_line.find("mining.subscribe") != std::string::npos);
    std::cout << "  [PASS] Mock pool received: " << sub_line << std::endl;

    // Pool responds with extranonce1="01020304" (4B) and extranonce2_size=4
    writeLine(*pool_stream, R"({"id": 1, "result": [[["mining.set_difficulty", "b4b66f04b0fc030c"], ["mining.notify", "ae6812eb4cd7735a302a8a9e12f94f2f"]], "01020304", 4], "error": null})").wait(waitScope);

    // B. Read mining.authorize from bridge
    std::string auth_line = readLine(*pool_stream, pool_buf).wait(waitScope);
    assert(auth_line.find("mining.authorize") != std::string::npos);
    std::cout << "  [PASS] Mock pool received: " << auth_line << std::endl;
    writeLine(*pool_stream, R"({"id": 2, "result": true, "error": null})").wait(waitScope);

    // C. Send mining.set_difficulty and mining.notify from pool
    writeLine(*pool_stream, R"({"id": null, "method": "mining.set_difficulty", "params": [2.0]})").wait(waitScope);

    std::string notify_msg = R"({"id": null, "method": "mining.notify", "params": ["65", "4d16b6f85af6e2198f44ae2a6de67f78487ae0eedf1ccd20ce0ac03200000000", "01000000010000000000000000000000000000000000000000000000000000000000000000ffffffff2002522c043c", "072f736c7573682f000000000100f2052a010000001976a914979e27c1a2f64121bf668e1a8bbdd8178d8a39a788ac00000000", [], "20000000", "1c2ac4af", "4f4e70e6", true]})";
    writeLine(*pool_stream, notify_msg).wait(waitScope);

    // Allow bridge to parse and setup job
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(waitScope);

    // 3. Connect downstream Stratum Local client to bridge's StratumTcpServer
    auto local_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", local_listen_port).wait(waitScope);
    auto local_client = local_addr->connect().wait(waitScope);

    // A. Send RegisterRequest
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("miner_test");
        req.setNominalHashRate(1000000000ULL);
        req.setUserAgent("TestMiner/1.0");
        writeFrame(*local_client, reg_msg).wait(waitScope);
    }

    // B. Read RegisterResponse
    {
        auto words = readFrame(*local_client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isRegisterResponse());
        assert(msg.getRegisterResponse().getStatus() == stratum::capnp::RegisterStatus::ACCEPTED);
        std::cout << "  [PASS] Bridge downstream client registered!" << std::endl;
    }

    // C. Read SetTarget
    {
        auto words = readFrame(*local_client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isSetTarget());
        std::cout << "  [PASS] Bridge downstream client received SetTarget!" << std::endl;
    }

    // D. Read MiningJob
    uint32_t received_job_id = 0;
    {
        auto words = readFrame(*local_client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isMiningJob());
        auto job = msg.getMiningJob();
        received_job_id = job.getJobId();
        assert(received_job_id == 0x65); // "65" in hex = 101
        std::cout << "  [PASS] Bridge downstream client received MiningJob: jobId=" << received_job_id << std::endl;
    }

    // E. Downstream client submits share
    {
        ::capnp::MallocMessageBuilder sub_msg;
        auto root = sub_msg.initRoot<stratum::capnp::StratumMessage>();
        auto sub = root.initSubmitShare();
        sub.setShareId(77);
        sub.setJobId(received_job_id);
        uint8_t en2[4] = {0x12, 0x34, 0x56, 0x78};
        sub.setMinerExtranonce(capnp::Data::Reader(en2, 4));
        sub.setNonce(0xdeadbeef);
        sub.setNtime(0x4f4e70e6);
        sub.setVersion(0x20000000);
        writeFrame(*local_client, sub_msg).wait(waitScope);
    }

    // F. Mock pool reads forwarded mining.submit
    std::string submit_line = readLine(*pool_stream, pool_buf).wait(waitScope);
    assert(submit_line.find("mining.submit") != std::string::npos);
    std::cout << "  [PASS] Mock pool received translated mining.submit: " << submit_line << std::endl;

    // Parse pool req id from submit_line
    stratum_local::Sv1Message pool_sub_msg;
    bool parsed = stratum_local::Sv1Protocol::parse_line(submit_line, pool_sub_msg);
    assert(parsed);

    // Mock pool returns accepted response
    std::string pool_resp = R"({"id": )" + pool_sub_msg.id_str + R"(, "result": true, "error": null})";
    writeLine(*pool_stream, pool_resp).wait(waitScope);

    // G. Downstream client receives ShareAck
    {
        auto words = readFrame(*local_client).wait(waitScope);
        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isShareResponse());
        auto sr = msg.getShareResponse();
        assert(sr.getShareId() == 77);
        assert(sr.getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        std::cout << "  [PASS] Bridge downstream client received ShareAck ACCEPTED!" << std::endl;
    }

    bridge->stop();
    std::cout << "  [PASS] Mode B Upstream Bridge test completed successfully!" << std::endl;
}

// =============================================================================
// Test 3: Chained Mode B -> Mode A (Upstream SV1 Pool -> Sv1UpstreamBridge ->
//         Sv1DownstreamGateway -> Multiple Downstream SV1 Miners)
// =============================================================================
void test_sv1_chained_bridge_and_gateway_e2e() {
    std::cout << "[RUN] test_sv1_chained_bridge_and_gateway_e2e (SV1 Pool -> Bridge -> Gateway -> SV1 Miners)..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t pool_port = 29554;
    const uint16_t local_bridge_port = 29555;
    const uint16_t sv1_gateway_port = 29556;

    // 1. Setup mock upstream SV1 pool listener
    auto pool_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", pool_port).wait(waitScope);
    auto pool_receiver = pool_addr->listen();

    // 2. Start Mode B Upstream Bridge (connects to pool_port, listens on local_bridge_port)
    stratum_local::Sv1UpstreamConfig bridge_cfg;
    bridge_cfg.pool_host = "127.0.0.1";
    bridge_cfg.pool_port = pool_port;
    bridge_cfg.user = "pool_acct";
    bridge_cfg.pass = "x";
    bridge_cfg.listen_host = "127.0.0.1";
    bridge_cfg.listen_port = local_bridge_port;

    auto bridge = std::make_unique<stratum_local::Sv1UpstreamBridge>(io_context, bridge_cfg);
    bridge->start().detach([](kj::Exception&&) {});

    auto pool_stream = pool_receiver->accept().wait(waitScope);
    std::string pool_buf;

    // Pool handshake with bridge (4B extranonce1="01020304", extranonce2_size=4)
    std::string sub_line = readLine(*pool_stream, pool_buf).wait(waitScope);
    assert(sub_line.find("mining.subscribe") != std::string::npos);
    writeLine(*pool_stream, R"({"id": 1, "result": [[["mining.set_difficulty", "1"], ["mining.notify", "2"]], "01020304", 4], "error": null})").wait(waitScope);

    std::string auth_line = readLine(*pool_stream, pool_buf).wait(waitScope);
    assert(auth_line.find("mining.authorize") != std::string::npos);
    writeLine(*pool_stream, R"({"id": 2, "result": true, "error": null})").wait(waitScope);

    // Pool broadcasts notify
    std::string notify_msg = R"({"id": null, "method": "mining.notify", "params": ["65", "4d16b6f85af6e2198f44ae2a6de67f78487ae0eedf1ccd20ce0ac03200000000", "01000000010000000000000000000000000000000000000000000000000000000000000000ffffffff2002522c043c", "072f736c7573682f000000000100f2052a010000001976a914979e27c1a2f64121bf668e1a8bbdd8178d8a39a788ac00000000", [], "20000000", "1c2ac4af", "4f4e70e6", true]})";
    writeLine(*pool_stream, notify_msg).wait(waitScope);
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(waitScope);

    // 3. Start Mode A Downstream Gateway (connects to local_bridge_port, listens on sv1_gateway_port)
    stratum_local::Sv1DownstreamConfig gw_cfg;
    gw_cfg.upstream_host = "127.0.0.1";
    gw_cfg.upstream_port = local_bridge_port;
    gw_cfg.listen_host = "127.0.0.1";
    gw_cfg.listen_port = sv1_gateway_port;
    gw_cfg.extranonce2_size = 2; // 2B extranonce1 + 2B extranonce2 = 4B pool extranonce2
    gw_cfg.initial_difficulty = 1.0;

    auto gateway = std::make_unique<stratum_local::Sv1DownstreamGateway>(io_context, gw_cfg);
    gateway->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(waitScope);

    // 4. Connect 2 downstream SV1 miners to Gateway and verify distinct extranonce1 assignments
    auto gw_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", sv1_gateway_port).wait(waitScope);
    auto miner1 = gw_addr->connect().wait(waitScope);
    auto miner2 = gw_addr->connect().wait(waitScope);
    std::string buf1, buf2;

    writeLine(*miner1, R"({"id": 1, "method": "mining.subscribe", "params": ["bm1370/1.0"]})").wait(waitScope);
    std::string sub1_line = readLine(*miner1, buf1).wait(waitScope);
    stratum_local::Sv1Message sub1_msg;
    bool ok1 = stratum_local::Sv1Protocol::parse_line(sub1_line, sub1_msg);
    assert(ok1); (void)ok1;
    stratum_local::Sv1SubscribeResult sub1_res;
    bool ok1_sub = stratum_local::Sv1Protocol::parse_subscribe_response(sub1_msg, sub1_res);
    assert(ok1_sub); (void)ok1_sub;
    if (stratum_local::to_hex(sub1_res.extranonce1) != "0000" || sub1_res.extranonce2_size != 2) std::abort();

    writeLine(*miner2, R"({"id": 1, "method": "mining.subscribe", "params": ["bm1370/1.0"]})").wait(waitScope);
    std::string sub2_line = readLine(*miner2, buf2).wait(waitScope);
    stratum_local::Sv1Message sub2_msg;
    bool ok2 = stratum_local::Sv1Protocol::parse_line(sub2_line, sub2_msg);
    assert(ok2); (void)ok2;
    stratum_local::Sv1SubscribeResult sub2_res;
    bool ok2_sub = stratum_local::Sv1Protocol::parse_subscribe_response(sub2_msg, sub2_res);
    assert(ok2_sub); (void)ok2_sub;
    if (stratum_local::to_hex(sub2_res.extranonce1) != "0001" || sub2_res.extranonce2_size != 2) std::abort();

    // Miner 2 submits a share with extranonce2="abcd" -> upstream pool must receive "0001abcd"
    writeLine(*miner2, R"({"id": 4, "method": "mining.submit", "params": ["worker2", "00000065", "abcd", "4f4e70e6", "00000002"]})").wait(waitScope);

    std::string pool_sub_line = readLine(*pool_stream, pool_buf).wait(waitScope);
    stratum_local::Sv1Message pool_sub_msg;
    bool ok_pool = stratum_local::Sv1Protocol::parse_line(pool_sub_line, pool_sub_msg);
    assert(ok_pool); (void)ok_pool;
    if (pool_sub_msg.params.size() < 5 || pool_sub_msg.params[2] != "0001abcd") std::abort();
    std::cout << "  [PASS] Chained SV1->SL->SV1 forwarded composite extranonce2=" << pool_sub_msg.params[2] << " to upstream pool!" << std::endl;

    std::string pool_resp = R"({"id": )" + pool_sub_msg.id_str + R"(, "result": true, "error": null})";
    writeLine(*pool_stream, pool_resp).wait(waitScope);

    std::string m2_ack = readLine(*miner2, buf2).wait(waitScope);
    assert(m2_ack.find("\"result\":true") != std::string::npos || m2_ack.find("\"result\": true") != std::string::npos);

    gateway->stop();
    bridge->stop();
    std::cout << "  [PASS] Chained Mode B -> Mode A test completed successfully!" << std::endl;
}

// =============================================================================
// Test 4: Industrial SV1 Mode A (8B Upstream Pool -> Sv1UpstreamBridge ->
//         Sv1DownstreamGateway -> Multiple SV1 Miners with extranonce2_size=4
//         and 4B slot prefix as extranonce1)
// =============================================================================
void test_sv1_chained_8byte_mode_a_e2e() {
    std::cout << "[RUN] test_sv1_chained_8byte_mode_a_e2e (8B SV1 Pool -> Bridge -> Gateway Mode A -> SV1 Miners)..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const uint16_t pool_port = 29557;
    const uint16_t local_bridge_port = 29558;
    const uint16_t sv1_gateway_port = 29559;

    auto pool_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", pool_port).wait(waitScope);
    auto pool_receiver = pool_addr->listen();

    stratum_local::Sv1UpstreamConfig bridge_cfg;
    bridge_cfg.pool_host = "127.0.0.1";
    bridge_cfg.pool_port = pool_port;
    bridge_cfg.user = "pool_acct_8b";
    bridge_cfg.pass = "x";
    bridge_cfg.listen_host = "127.0.0.1";
    bridge_cfg.listen_port = local_bridge_port;

    auto bridge = std::make_unique<stratum_local::Sv1UpstreamBridge>(io_context, bridge_cfg);
    bridge->start().detach([](kj::Exception&&) {});

    auto pool_stream = pool_receiver->accept().wait(waitScope);
    std::string pool_buf;

    // Pool handshake with bridge: 4B extranonce1="01020304", extranonce2_size=8 (downstream allocation budget)
    std::string sub_line = readLine(*pool_stream, pool_buf).wait(waitScope);
    assert(sub_line.find("mining.subscribe") != std::string::npos);
    writeLine(*pool_stream, R"({"id": 1, "result": [[["mining.set_difficulty", "1"], ["mining.notify", "2"]], "01020304", 8], "error": null})").wait(waitScope);

    std::string auth_line = readLine(*pool_stream, pool_buf).wait(waitScope);
    assert(auth_line.find("mining.authorize") != std::string::npos);
    writeLine(*pool_stream, R"({"id": 2, "result": true, "error": null})").wait(waitScope);

    std::string notify_msg = R"({"id": null, "method": "mining.notify", "params": ["65", "4d16b6f85af6e2198f44ae2a6de67f78487ae0eedf1ccd20ce0ac03200000000", "01000000010000000000000000000000000000000000000000000000000000000000000000ffffffff2402522c043c", "072f736c7573682f000000000100f2052a010000001976a914979e27c1a2f64121bf668e1a8bbdd8178d8a39a788ac00000000", [], "20000000", "1c2ac4af", "4f4e70e6", true]})";
    writeLine(*pool_stream, notify_msg).wait(waitScope);
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(waitScope);

    // Start Mode A Downstream Gateway with extranonce2_size = 4
    stratum_local::Sv1DownstreamConfig gw_cfg;
    gw_cfg.upstream_host = "127.0.0.1";
    gw_cfg.upstream_port = local_bridge_port;
    gw_cfg.listen_host = "127.0.0.1";
    gw_cfg.listen_port = sv1_gateway_port;
    gw_cfg.extranonce2_size = 4;
    gw_cfg.initial_difficulty = 1.0;

    auto gateway = std::make_unique<stratum_local::Sv1DownstreamGateway>(io_context, gw_cfg);
    gateway->start().detach([](kj::Exception&&) {});
    io_context.provider->getTimer().afterDelay(50 * kj::MILLISECONDS).wait(waitScope);

    auto gw_addr = io_context.provider->getNetwork().parseAddress("127.0.0.1", sv1_gateway_port).wait(waitScope);
    auto miner1 = gw_addr->connect().wait(waitScope);
    auto miner2 = gw_addr->connect().wait(waitScope);
    std::string buf1, buf2;

    // Gateway receives empty sessionExtranonce from bridge.
    // Miner 1 gets 4-byte slot 0 -> "00000000"
    // Miner 2 gets 4-byte slot 1 -> "00000001"
    writeLine(*miner1, R"({"id": 1, "method": "mining.subscribe", "params": ["bm1370/1.0"]})").wait(waitScope);
    std::string sub1_line = readLine(*miner1, buf1).wait(waitScope);
    stratum_local::Sv1Message sub1_msg;
    assert(stratum_local::Sv1Protocol::parse_line(sub1_line, sub1_msg));
    stratum_local::Sv1SubscribeResult sub1_res;
    assert(stratum_local::Sv1Protocol::parse_subscribe_response(sub1_msg, sub1_res));
    assert(stratum_local::to_hex(sub1_res.extranonce1) == "00000000");
    assert(sub1_res.extranonce2_size == 4);

    writeLine(*miner2, R"({"id": 1, "method": "mining.subscribe", "params": ["bm1370/1.0"]})").wait(waitScope);
    std::string sub2_line = readLine(*miner2, buf2).wait(waitScope);
    stratum_local::Sv1Message sub2_msg;
    assert(stratum_local::Sv1Protocol::parse_line(sub2_line, sub2_msg));
    stratum_local::Sv1SubscribeResult sub2_res;
    assert(stratum_local::Sv1Protocol::parse_subscribe_response(sub2_msg, sub2_res));
    assert(stratum_local::to_hex(sub2_res.extranonce1) == "00000001");
    assert(sub2_res.extranonce2_size == 4);

    // Miner 2 submits a share with 4-byte extranonce2="cafebabe"
    // Upstream pool must receive 8-byte extranonce2 = "00000001cafebabe"
    writeLine(*miner2, R"({"id": 4, "method": "mining.submit", "params": ["worker2", "00000065", "cafebabe", "4f4e70e6", "00000002"]})").wait(waitScope);

    std::string pool_sub_line = readLine(*pool_stream, pool_buf).wait(waitScope);
    stratum_local::Sv1Message pool_sub_msg;
    assert(stratum_local::Sv1Protocol::parse_line(pool_sub_line, pool_sub_msg));
    assert(pool_sub_msg.params.size() >= 5);
    assert(pool_sub_msg.params[2] == "00000001cafebabe");
    std::cout << "  [PASS] Chained 8B SV1 Mode A forwarded extranonce2=" << pool_sub_msg.params[2] << "!" << std::endl;

    std::string pool_resp = R"({"id": )" + pool_sub_msg.id_str + R"(, "result": true, "error": null})";
    writeLine(*pool_stream, pool_resp).wait(waitScope);

    std::string m2_ack = readLine(*miner2, buf2).wait(waitScope);
    assert(m2_ack.find("\"result\":true") != std::string::npos || m2_ack.find("\"result\": true") != std::string::npos);

    gateway->stop();
    bridge->stop();
    std::cout << "  [PASS] Industrial 8B SV1 Mode A test completed successfully!" << std::endl;
}

int main() {
    test_sv1_downstream_gateway_e2e();
    test_sv1_upstream_bridge_e2e();
    test_sv1_chained_bridge_and_gateway_e2e();
    test_sv1_chained_8byte_mode_a_e2e();
    std::cout << "\n>>> ALL SV1 PROXY END-TO-END TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
