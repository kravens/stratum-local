#include "stratum-local/framing.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/router/stratum_router.h"
#include "stratum-local/upstream_connection.h"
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

    // Oversized frame (> MAX_FRAME_SIZE = 1 MiB) encoded in 8-byte Cap'n Proto stream header
    uint32_t bad_hdr[2] = {0, static_cast<uint32_t>((MAX_FRAME_SIZE / sizeof(capnp::word)) + 1)};
    pipe.out->write(bad_hdr, sizeof(bad_hdr)).wait(ws);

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

    // Invalid upstream frame (SetTarget with 16-byte target instead of 32) must terminate loop with DISCONNECTED
    {
        auto bad_pipe = io.provider->newOneWayPipe();
        ::capnp::MallocMessageBuilder builder;
        auto st = builder.initRoot<stratum::capnp::StratumMessage>().initSetTarget();
        std::vector<uint8_t> short_target(16, 0xaa);
        st.setTarget(capnp::Data::Reader(short_target.data(), short_target.size()));
        writeFrame(*bad_pipe.out, builder).wait(ws);

        int bad_count = 0;
        bool threw = false;
        try {
            runFramedMessageLoop(*bad_pipe.in, "[TEST]", []() { return true; },
                [&bad_count](const stratum::capnp::StratumMessage::Reader&) {
                    bad_count++;
                }).wait(ws);
        } catch (const kj::Exception& e) {
            threw = (e.getType() == kj::Exception::Type::DISCONNECTED);
        }
        assert(threw);
        assert(bad_count == 0);
    }

    // Multi-segment Cap'n Proto frame must be rejected by readFrame (BIP §1.1)
    {
        auto multi_pipe = io.provider->newOneWayPipe();
        ::capnp::MallocMessageBuilder multi_msg(2, ::capnp::AllocationStrategy::FIXED_SIZE);
        auto req = multi_msg.initRoot<stratum::capnp::StratumMessage>().initRegisterRequest();
        req.setUserIdentity("multi-segment-upstream-identity-exceeding-two-words");
        req.setUserAgent("multi-segment-upstream-agent-exceeding-two-words");
        assert(multi_msg.getSegmentsForOutput().size() > 1);
        writeFrame(*multi_pipe.out, multi_msg).wait(ws);

        bool threw = false;
        try {
            (void)readFrame(*multi_pipe.in).wait(ws);
        } catch (const kj::Exception&) {
            threw = true;
        }
        assert(threw);
    }

    std::cout << "  -> PASSED" << std::endl;
}

void test_upstream_state_identity_naming() {
    std::cout << "[TEST] test_upstream_state_identity_naming..." << std::endl;

    // 1. Without a tag or server identity.
    {
        StratumRouter::UpstreamState u;
        u.index = 0;
        assert(u.name() == "Upstream[0]");

        u.server_identity = "sl-server";
        assert(u.name() == "Upstream[0] (sl-server)");

        u.index = 1;
        u.server_identity = "ocean-pool";
        assert(u.name() == "Upstream[1] (ocean-pool)");

        // The identity is not unique across upstreams; the index stays.
        u.server_identity = "sl-server";
        assert(u.name() == "Upstream[1] (sl-server)");

        u.server_identity = "-";
        assert(u.name() == "Upstream[1]");
    }

    std::cout << "  -> PASSED" << std::endl;
}

void test_upstream_connection_lifecycle() {
    std::cout << "[TEST] test_upstream_connection_lifecycle..." << std::endl;
    assert(to_hex_u32(0x1fffe000u) == "1fffe000");
    assert(to_hex_u32(0x00000065u) == "00000065");

    auto io = kj::setupAsyncIo();
    auto& ws = io.waitScope;

    auto addr = io.provider->getNetwork().parseAddress("127.0.0.1", 0).wait(ws);
    auto receiver = addr->listen();
    uint16_t port = static_cast<uint16_t>(receiver->getPort());

    size_t connects = 0;
    size_t connected_disconnects = 0;

    UpstreamConnection conn(
        io,
        Endpoint::parse("tcp://127.0.0.1:" + std::to_string(port)),
        UpstreamConnection::Callbacks{
            .display_name = []() { return std::string("mock-upstream"); },
            .on_connect = [&](kj::AsyncIoStream&) -> kj::Promise<void> {
                ++connects;
                return conn.writeText("HELLO\n");
            },
            .read_loop = [&](kj::AsyncIoStream& stream) -> kj::Promise<void> {
                auto buf = kj::heapArray<uint8_t>(64);
                auto ptr = buf.begin();
                return stream.read(ptr, 1, 64).then([buf = kj::mv(buf)](size_t n) -> kj::Promise<void> {
                    if (n == 0) {
                        return KJ_EXCEPTION(DISCONNECTED, "Remote closed");
                    }
                    return kj::READY_NOW;
                });
            },
            .on_disconnect = [&](bool was_connected) {
                if (was_connected) {
                    ++connected_disconnects;
                }
            },
        },
        20 * kj::MILLISECONDS);

    conn.start();

    // 1. Accept first connection and verify handshake + serialized back-to-back writes
    auto server_conn1 = receiver->accept().wait(ws);
    io.provider->getTimer().afterDelay(10 * kj::MILLISECONDS).wait(ws);
    assert(conn.isConnected());
    assert(connects == 1);

    assert(conn.enqueueText("ONE\n"));
    assert(conn.enqueueText("TWO\n"));

    char rx_buf[16] = {};
    readExact(*server_conn1, rx_buf, 14).wait(ws);
    assert(std::string(rx_buf, 14) == "HELLO\nONE\nTWO\n");

    // 2. Drop remote connection; verify on_disconnect(true) fires and auto-reconnect succeeds
    server_conn1 = nullptr;
    auto server_conn2 = receiver->accept().wait(ws);
    io.provider->getTimer().afterDelay(10 * kj::MILLISECONDS).wait(ws);
    assert(connected_disconnects == 1);
    assert(connects == 2);
    assert(conn.isConnected());

    char rx_buf2[8] = {};
    readExact(*server_conn2, rx_buf2, 6).wait(ws);
    assert(std::string(rx_buf2, 6) == "HELLO\n");

    conn.stop();
    assert(!conn.isConnected());
    assert(!conn.enqueueText("AFTER_STOP\n"));

    std::cout << "  -> PASSED" << std::endl;
}

int main() {
    test_read_exact_and_write_frame();
    test_read_frame_invalid_length();
    test_perform_upstream_registration();
    test_framed_message_loop();
    test_upstream_state_identity_naming();
    test_upstream_connection_lifecycle();
    std::cout << "\nALL FRAMING TESTS PASSED!" << std::endl;
    return 0;
}
