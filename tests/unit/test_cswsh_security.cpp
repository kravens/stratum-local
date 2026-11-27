#include "stratum-local/ws_server.h"
#include "proto/stratum.capnp.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/async-io.h>
#include <cassert>
#include <iostream>

void test_is_origin_allowed() {
    std::cout << "[RUN] test_is_origin_allowed..." << std::endl;

    std::vector<std::string> empty_whitelist;

    // 1. Missing or empty Origin (native clients, curl) -> MUST be allowed
    assert(stratum_local::StratumWsServer::isOriginAllowed(nullptr, empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("", empty_whitelist) == true);

    // 2. Localhost and loopback interfaces -> MUST be allowed
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://localhost", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://localhost:3000", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("https://localhost:8443", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://127.0.0.1", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://127.0.0.1:8080", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("https://127.0.0.1:8443", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://[::1]", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://[::1]:8080", empty_whitelist) == true);

    // 3. mDNS .local domains -> MUST be allowed
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://umbrel.local", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://umbrel.local:8080", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("https://bitaxe-601-gamma.local:80", empty_whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://local", empty_whitelist) == true);

    // 4. Unauthorized origins -> MUST be rejected
    assert(stratum_local::StratumWsServer::isOriginAllowed("https://malicious-site.example", empty_whitelist) == false);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://evil.com", empty_whitelist) == false);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://evil-local.com", empty_whitelist) == false);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://evil.local.attacker.com", empty_whitelist) == false);
    assert(stratum_local::StratumWsServer::isOriginAllowed("ftp://localhost", empty_whitelist) == false);

    // 5. Configured whitelist domains
    std::vector<std::string> whitelist = {"umbrel.lan", "*.miningfarm.internal", "my-dashboard.com"};
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://umbrel.lan", whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://umbrel.lan:8080", whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("https://rig01.miningfarm.internal:8443", whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://my-dashboard.com", whitelist) == true);
    assert(stratum_local::StratumWsServer::isOriginAllowed("https://app.my-dashboard.com", whitelist) == true);

    // Outside whitelist -> still rejected
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://otherfarm.internal", whitelist) == false);
    assert(stratum_local::StratumWsServer::isOriginAllowed("http://fake-my-dashboard.com", whitelist) == false);

    std::cout << "  [PASS] All CSWSH Origin validation scenarios verified." << std::endl;
}

void test_json_websocket_and_mining_policy() {
    std::cout << "[RUN] test_json_websocket_and_mining_policy..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    // Test 1: JSON mining disabled by default (policy guard)
    {
        stratum_local::StratumWsServer server(8080, /*accept_shares=*/false);

        auto pipe = kj::newWebSocketPipe();
        auto server_ws = kj::mv(pipe.ends[0]);
        auto client_ws = kj::mv(pipe.ends[1]);

        auto server_promise = server.acceptSession(kj::mv(server_ws), stratum_local::SessionType::JSON).eagerlyEvaluate(nullptr);
        assert(server.activeClientCount() == 1);
        assert(server.activeJsonClientCount() == 1);
        assert(server.activeCapnpClientCount() == 0);

        // Client sends SubmitShare JSON
        std::string share_json = R"({"submitShare":{"shareId":101,"jobId":5,"nonce":12345,"ntime":1700000000,"version":536870912,"coinbaseWeightNeed":2000}})";
        kj::ArrayPtr<const char> slice(share_json.data(), share_json.size());
        client_ws->send(slice).wait(waitScope);

        // Server MUST close connection with policy code 1008
        auto msg = client_ws->receive(65536).wait(waitScope);
        assert(msg.is<kj::WebSocket::Close>());
        auto& close = msg.get<kj::WebSocket::Close>();
        assert(close.code == 1008);
        std::cout << "  [PASS] SubmitShare over /ws/json correctly rejected with code 1008 when JSON mining is disabled." << std::endl;
    }

    // Test 2: JSON mining enabled
    {
        stratum_local::StratumWsServer server(8080, /*accept_shares=*/true);

        server.setShareCallback([](const stratum::capnp::SubmitShare::Reader& share, std::shared_ptr<stratum_local::WsClientSession>) -> stratum_local::WsShareResult {
            assert(share.getShareId() == 202);
            assert(share.getJobId() == 7);
            return {stratum::capnp::ShareStatus::ACCEPTED, "", false, std::nullopt, 4.0, "000000000019d6689c085ae165831e934ff763ae46a2a6c172b3f1b60a8ce26f"};
        });

        auto pipe = kj::newWebSocketPipe();
        auto server_ws = kj::mv(pipe.ends[0]);
        auto client_ws = kj::mv(pipe.ends[1]);

        auto server_promise = server.acceptSession(kj::mv(server_ws), stratum_local::SessionType::JSON).eagerlyEvaluate(nullptr);

        // 1. Client registers over JSON
        std::string reg_json = R"({"registerRequest":{"userIdentity":"web-dashboard-01","nominalHashRate":1000000000,"userAgent":"WebClient"}})";
        kj::ArrayPtr<const char> reg_slice(reg_json.data(), reg_json.size());
        client_ws->send(reg_slice).wait(waitScope);

        auto reg_msg = client_ws->receive(65536).wait(waitScope);
        assert(reg_msg.is<kj::String>());
        auto& reg_resp_str = reg_msg.get<kj::String>();
        assert(std::string(reg_resp_str.cStr()).find("registerResponse") != std::string::npos);
        assert(std::string(reg_resp_str.cStr()).find("accepted") != std::string::npos);

        auto target_msg = client_ws->receive(65536).wait(waitScope);
        assert(target_msg.is<kj::String>());
        auto& target_str = target_msg.get<kj::String>();
        assert(std::string(target_str.cStr()).find("setTarget") != std::string::npos);

        // 2. Client submits share over JSON
        std::string share_json = R"({"submitShare":{"shareId":202,"jobId":7,"nonce":99999,"ntime":1700000000,"version":536870912,"coinbaseWeightNeed":2000}})";
        kj::ArrayPtr<const char> share_slice(share_json.data(), share_json.size());
        client_ws->send(share_slice).wait(waitScope);

        auto share_msg = client_ws->receive(65536).wait(waitScope);
        assert(share_msg.is<kj::String>());
        auto& share_resp_str = share_msg.get<kj::String>();
        assert(std::string(share_resp_str.cStr()).find("shareResponse") != std::string::npos);
        assert(std::string(share_resp_str.cStr()).find("accepted") != std::string::npos);
        assert(std::string(share_resp_str.cStr()).find("_meta") != std::string::npos);
        assert(std::string(share_resp_str.cStr()).find("000000000019d6689c085ae165831e934ff763ae46a2a6c172b3f1b60a8ce26f") != std::string::npos);

        std::cout << "  [PASS] SubmitShare over /ws/json accepted with enriched _meta when JSON mining is enabled." << std::endl;
    }
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << " Running CSWSH & JSON Companion Tests   " << std::endl;
    std::cout << "========================================" << std::endl;

    test_is_origin_allowed();
    test_json_websocket_and_mining_policy();

    std::cout << "All CSWSH and JSON Companion tests passed!" << std::endl;
    return 0;
}
