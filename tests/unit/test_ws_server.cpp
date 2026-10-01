#include "stratum-ws/ws_server.h"
#include "proto/stratum.capnp.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/async-io.h>
#include <cassert>
#include <iostream>

void test_metrics_and_status() {
    std::cout << "[RUN] test_metrics_and_status..." << std::endl;

    stratum_ws::StratumWsServer server(8336);
    assert(server.activeClientCount() == 0);

    std::string metrics = server.generatePrometheusMetrics();
    assert(metrics.find("stratum_ws_connected_clients 0") != std::string::npos);

    std::cout << "  [PASS] Prometheus metrics format verified." << std::endl;
}

void test_websocket_session_lifecycle() {
    std::cout << "[RUN] test_websocket_session_lifecycle..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    stratum_ws::StratumWsServer server(8336);

    // Create an in-memory WebSocket bidirectional pipe
    auto pipe = kj::newWebSocketPipe();
    auto server_ws = kj::mv(pipe.ends[0]);
    auto client_ws = kj::mv(pipe.ends[1]);

    // Server accepts session asynchronously
    auto server_promise = server.acceptSession(kj::mv(server_ws)).eagerlyEvaluate(nullptr);
    assert(server.activeClientCount() == 1);

    // 1. Client sends RegisterRequest
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto reg_root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto reg_req = reg_root.initRegisterRequest();
        reg_req.setUserIdentity("axe-worker-01");
        reg_req.setNominalHashRate(500e9f); // 500 GH/s
        reg_req.setVendor("Bitaxe Ultra");
        reg_req.setDelegatePayouts(true);
        reg_req.setDelegateScriptSig(true);
        reg_req.setDelegateVoting(true);

        auto flat_reg = capnp::messageToFlatArray(reg_msg);
        client_ws->send(flat_reg.asBytes()).wait(waitScope);

        // Receive RegisterResponse
        auto msg = client_ws->receive(65536).wait(waitScope);
        assert(msg.is<kj::Array<kj::byte>>());
        auto& bytes = msg.get<kj::Array<kj::byte>>();
        assert(bytes.size() % sizeof(capnp::word) == 0);

        kj::ArrayPtr<const capnp::word> words(reinterpret_cast<const capnp::word*>(bytes.begin()), bytes.size() / sizeof(capnp::word));
        capnp::FlatArrayMessageReader reader(words);
        auto stratum_msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(stratum_msg.isRegisterResponse());
        auto reg_resp = stratum_msg.getRegisterResponse();
        assert(reg_resp.getSessionId() == 1);
        assert(reg_resp.getPayoutsPolicy() == stratum::capnp::DelegationPolicy::SERVER_MANAGED);
        assert(reg_resp.getExtranoncePrefix().size() > 0);
        std::cout << "  [PASS] RegisterRequest / RegisterResponse roundtrip." << std::endl;
    }

    // 2. Client sends SubmitShare
    {
        ::capnp::MallocMessageBuilder share_msg;
        auto share_root = share_msg.initRoot<stratum::capnp::StratumMessage>();
        auto share_req = share_root.initSubmitShare();
        share_req.setShareId(1042);
        share_req.setJobId(88);
        share_req.setNonce(0x12345678);
        share_req.setNtime(1700000010);
        share_req.setVersion(0x20000000);

        auto flat_share = capnp::messageToFlatArray(share_msg);
        client_ws->send(flat_share.asBytes()).wait(waitScope);

        // Receive ShareResponse
        auto msg = client_ws->receive(65536).wait(waitScope);
        assert(msg.is<kj::Array<kj::byte>>());
        auto& bytes = msg.get<kj::Array<kj::byte>>();

        kj::ArrayPtr<const capnp::word> words(reinterpret_cast<const capnp::word*>(bytes.begin()), bytes.size() / sizeof(capnp::word));
        capnp::FlatArrayMessageReader reader(words);
        auto stratum_msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(stratum_msg.isShareResponse());
        auto share_resp = stratum_msg.getShareResponse();
        assert(share_resp.getShareId() == 1042);
        assert(share_resp.getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        std::cout << "  [PASS] SubmitShare / ShareResponse roundtrip." << std::endl;
    }

    // 3. Server broadcasts MiningJob
    {
        ::capnp::MallocMessageBuilder job_msg;
        auto job_root = job_msg.initRoot<stratum::capnp::StratumMessage>();
        auto job = job_root.initMiningJob();
        job.setJobId(777);
        job.setHeight(840001);

        auto flat_job = capnp::messageToFlatArray(job_msg);
        std::vector<uint8_t> job_buf(reinterpret_cast<const uint8_t*>(flat_job.asBytes().begin()), reinterpret_cast<const uint8_t*>(flat_job.asBytes().end()));
        
        // Start broadcast (unbuffered pipe requires concurrent receive)
        auto broadcast_promise = server.broadcastMiningJob(job_buf);

        // Client receives broadcasted job
        auto msg = client_ws->receive(65536).wait(waitScope);
        broadcast_promise.wait(waitScope);

        assert(msg.is<kj::Array<kj::byte>>());
        auto& bytes = msg.get<kj::Array<kj::byte>>();

        kj::ArrayPtr<const capnp::word> words(reinterpret_cast<const capnp::word*>(bytes.begin()), bytes.size() / sizeof(capnp::word));
        capnp::FlatArrayMessageReader reader(words);
        auto stratum_msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(stratum_msg.isMiningJob());
        assert(stratum_msg.getMiningJob().getJobId() == 777);
        std::cout << "  [PASS] Server job broadcast delivered to connected client." << std::endl;
    }

    // 4. Protocol Defensive Enforcement: Text frame must be rejected with close code 1003
    {
        auto send_text = client_ws->send(kj::StringPtr("Invalid JSON or plain text"));

        auto msg = client_ws->receive(65536).wait(waitScope);
        send_text.wait(waitScope);

        assert(msg.is<kj::WebSocket::Close>());
        auto& close_info = msg.get<kj::WebSocket::Close>();
        assert(close_info.code == 1003);
        std::cout << "  [PASS] Text frame rejected with WebSocket close code 1003." << std::endl;
    }

    // Clean up
    server_promise.wait(waitScope);

    assert(server.activeClientCount() == 0);
    std::cout << "  [PASS] Session closed and registry cleaned up." << std::endl;
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << " Stratum-WS Phase 3 Unit Tests         " << std::endl;
    std::cout << "========================================" << std::endl;

    test_metrics_and_status();
    test_websocket_session_lifecycle();

    std::cout << "All Stratum-WS Phase 3 tests passed successfully!" << std::endl;
    return 0;
}
