#include "stratum-local/framing.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/failover_arbiter.h"
#include "stratum-local/hashrate_splitter.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <cassert>
#include <iostream>
#include <vector>
#include <string>

using namespace stratum_local;

void test_read_exact_and_write_frame() {
    std::cout << "[TEST] test_read_exact_and_write_frame..." << std::endl;
    auto io = kj::setupAsyncIo();
    auto& ws = io.waitScope;

    auto pipe = io.provider->newOneWayPipe();

    // 1. Write frame
    ::capnp::MallocMessageBuilder builder;
    auto root = builder.initRoot<stratum::capnp::StratumMessage>();
    auto st = root.initSetTarget();
    std::vector<uint8_t> target(32, 0x11);
    st.setTarget(capnp::Data::Reader(target.data(), target.size()));

    writeFrame(*pipe.out, builder).wait(ws);

    // 2. Read frame
    auto words = readFrame(*pipe.in).wait(ws);
    assert(words.size() > 0);

    ::capnp::FlatArrayMessageReader reader(words);
    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
    assert(msg.isSetTarget());
    assert(msg.getSetTarget().getTarget().size() == 32);
    assert(msg.getSetTarget().getTarget()[0] == 0x11);

    std::cout << "  -> PASSED" << std::endl;
}

void test_read_frame_invalid_length() {
    std::cout << "[TEST] test_read_frame_invalid_length..." << std::endl;
    auto io = kj::setupAsyncIo();
    auto& ws = io.waitScope;

    auto pipe = io.provider->newOneWayPipe();

    // Oversized frame (> 16 KiB)
    uint32_t bad_len = htonl(64 * 1024);
    pipe.out->write(&bad_len, 4).wait(ws);

    bool threw = false;
    try {
        readFrame(*pipe.in).wait(ws);
    } catch (const kj::Exception& e) {
        threw = true;
    }
    assert(threw);

    std::cout << "  -> PASSED" << std::endl;
}

void test_perform_upstream_registration() {
    std::cout << "[TEST] test_perform_upstream_registration..." << std::endl;
    auto io = kj::setupAsyncIo();
    auto& ws = io.waitScope;

    auto pipe = io.provider->newTwoWayPipe();

    // Handle server registration reply
    auto server_task = readFrame(*pipe.ends[1]).then([&pipe](kj::Array<capnp::word> words) mutable -> kj::Promise<void> {
        ::capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isRegisterRequest());
        assert(msg.getRegisterRequest().getUserIdentity() == "test-worker");

        ::capnp::MallocMessageBuilder resp_builder;
        auto root = resp_builder.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initRegisterResponse();
        resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
        resp.setNetworkMagic(0xD9B4BEF9);
        resp.setServerIdentity("test-mock-server");
        resp.setServerAgent("mock/1.0.0");
        std::vector<uint8_t> session_en = {0xaa, 0xbb, 0xcc};
        resp.setSessionExtranonce(capnp::Data::Reader(session_en.data(), session_en.size()));

        return writeFrame(*pipe.ends[1], resp_builder);
    });

    server_task.detach([](kj::Exception&& e) {
        std::cerr << "Server task failed: " << e.getDescription().cStr() << std::endl;
        assert(false);
    });

    UpstreamRegistrationConfig cfg;
    cfg.user_identity = "test-worker";
    cfg.nominal_hashrate = 1000000;
    cfg.user_agent = "test-agent/0.1";
    cfg.expected_magic = 0xD9B4BEF9;

    auto info = performUpstreamRegistration(*pipe.ends[0], "TestUpstream", cfg).wait(ws);
    assert(info.server_identity == "test-mock-server");
    assert(info.server_agent == "mock/1.0.0");
    assert(info.network_magic == 0xD9B4BEF9);
    assert(info.session_extranonce.size() == 3);
    assert(info.session_extranonce[0] == 0xaa);

    std::cout << "  -> PASSED" << std::endl;
}

void test_framed_message_loop() {
    std::cout << "[TEST] test_framed_message_loop..." << std::endl;
    auto io = kj::setupAsyncIo();
    auto& ws = io.waitScope;

    auto pipe = io.provider->newOneWayPipe();

    // Write 3 messages
    for (uint32_t i = 1; i <= 3; ++i) {
        ::capnp::MallocMessageBuilder builder;
        auto root = builder.initRoot<stratum::capnp::StratumMessage>();
        auto st = root.initSetTarget();
        std::vector<uint8_t> target(32, static_cast<uint8_t>(i));
        st.setTarget(capnp::Data::Reader(target.data(), target.size()));
        writeFrame(*pipe.out, builder).wait(ws);
    }
    pipe.out = nullptr; // close writer to terminate loop

    int count = 0;
    auto loop_promise = runFramedMessageLoop(*pipe.in, "[TEST]", []() { return true; },
        [&count](const stratum::capnp::StratumMessage::Reader& msg) {
            assert(msg.isSetTarget());
            count++;
        });

    bool loop_finished = false;
    try {
        loop_promise.wait(ws);
        loop_finished = true;
    } catch (const kj::Exception& e) {
        // Expected EOF/DISCONNECTED when pipe is closed
        loop_finished = true;
    }
    assert(loop_finished);
    assert(count == 3);

    std::cout << "  -> PASSED" << std::endl;
}

void test_upstream_state_identity_naming() {
    std::cout << "[TEST] test_upstream_state_identity_naming..." << std::endl;

    // 1. FailoverArbiter::UpstreamState
    {
        FailoverArbiter::UpstreamState u;
        u.index = 0;
        assert(u.name() == "Upstream[0]");

        u.server_identity = "stratum-locald";
        assert(u.name() == "stratum-locald");

        u.index = 1;
        u.server_identity = "ocean-pool";
        assert(u.name() == "ocean-pool");
    }

    // 2. HashrateSplitter::UpstreamState
    {
        HashrateSplitter::UpstreamState u;
        u.index = 0;
        assert(u.name() == "Upstream[0]");

        u.config.tag = "solo";
        assert(u.name() == "Upstream[0:solo]");

        u.server_identity = "solo-primary";
        assert(u.name() == "solo-primary");
    }

    std::cout << "  -> PASSED" << std::endl;
}

int main() {
    test_read_exact_and_write_frame();
    test_read_frame_invalid_length();
    test_perform_upstream_registration();
    test_framed_message_loop();
    test_upstream_state_identity_naming();
    std::cout << "\nALL FRAMING TESTS PASSED!" << std::endl;
    return 0;
}
