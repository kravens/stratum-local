#include "stratum-local/tcp_server.h"
#include "proto/stratum.capnp.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/async-io.h>
#include <arpa/inet.h>
#include <cassert>
#include <iostream>

namespace {

kj::Promise<void> readExact(kj::AsyncInputStream& stream, uint8_t* buffer, size_t remaining) {
    return stream.read(buffer, 1, remaining).then([&stream, buffer, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Peer disconnected");
        }
        if (amount >= remaining) {
            return kj::READY_NOW;
        }
        return readExact(stream, buffer + amount, remaining - amount);
    });
}

} // anonymous namespace

void test_tcp_server_lifecycle() {
    std::cout << "[RUN] test_tcp_server_lifecycle..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    stratum_local::StratumTcpServer server(3332);
    assert(server.activeClientCount() == 0);

    // Prepare a mock mining job template
    {
        ::capnp::MallocMessageBuilder job_msg;
        auto root = job_msg.initRoot<stratum::capnp::StratumMessage>();
        auto job = root.initMiningJob();
        job.setJobId(101);
        job.setHeight(840000);
        auto words = capnp::messageToFlatArray(job_msg);
        auto bytes = words.asBytes();
        server.setCurrentJob(std::vector<uint8_t>(bytes.begin(), bytes.end()));
    }

    // Connect via in-memory two-way pipe
    auto pipe = io_context.provider->newTwoWayPipe();
    auto server_stream = kj::mv(pipe.ends[0]);
    auto client_stream = kj::mv(pipe.ends[1]);

    auto server_promise = server.acceptSession(kj::mv(server_stream)).eagerlyEvaluate(nullptr);

    // 1. Client sends framed RegisterRequest
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("axe-01");
        req.setNominalHashRate(500000000000ULL);
        req.setUserAgent("Bitaxe Ultra");

        auto words = capnp::messageToFlatArray(reg_msg);
        auto bytes = words.asBytes();
        uint32_t len = static_cast<uint32_t>(bytes.size());
        uint32_t len_be = htonl(len);

        client_stream->write(&len_be, 4).wait(waitScope);
        client_stream->write(bytes.begin(), bytes.size()).wait(waitScope);

        // 2. Client receives framed RegisterResponse
        uint8_t resp_len_buf[4];
        readExact(*client_stream, resp_len_buf, 4).wait(waitScope);
        uint32_t resp_len = ntohl(*reinterpret_cast<uint32_t*>(resp_len_buf));
        assert(resp_len > 0);

        auto resp_words = kj::heapArray<capnp::word>(resp_len / sizeof(capnp::word));
        readExact(*client_stream, reinterpret_cast<uint8_t*>(resp_words.begin()), resp_len).wait(waitScope);

        capnp::FlatArrayMessageReader reg_reader(resp_words);
        auto reg_msg_read = reg_reader.getRoot<stratum::capnp::StratumMessage>();
        assert(reg_msg_read.isRegisterResponse());
        auto reg_resp = reg_msg_read.getRegisterResponse();
        assert(reg_resp.getStatus() == stratum::capnp::RegisterStatus::ACCEPTED);
        assert(reg_resp.getServerAgent() == "stratum-locald/0.1.0");
        assert(reg_resp.getWorkerPrefix() == 0x10000000U);
        assert(stratum_local::PrefixSlicer::leb4_budget(reg_resp.getWorkerPrefix()) == 28);
        std::cout << "  [PASS] Received framed RegisterResponse: agent=" << reg_resp.getServerAgent().cStr() << std::endl;

        // 3. Client receives initial SetTarget immediately after RegisterResponse
        uint8_t target_len_buf[4];
        readExact(*client_stream, target_len_buf, 4).wait(waitScope);
        uint32_t target_len = ntohl(*reinterpret_cast<uint32_t*>(target_len_buf));
        assert(target_len > 0);

        auto target_words = kj::heapArray<capnp::word>(target_len / sizeof(capnp::word));
        readExact(*client_stream, reinterpret_cast<uint8_t*>(target_words.begin()), target_len).wait(waitScope);

        capnp::FlatArrayMessageReader target_reader(target_words);
        auto target_msg_read = target_reader.getRoot<stratum::capnp::StratumMessage>();
        assert(target_msg_read.isSetTarget());
        assert(target_msg_read.getSetTarget().getTarget().size() == 32);
        std::cout << "  [PASS] Received initial framed SetTarget (32 bytes)" << std::endl;

        // 4. Client receives cached MiningJob immediately after SetTarget
        uint8_t job_len_buf[4];
        readExact(*client_stream, job_len_buf, 4).wait(waitScope);
        uint32_t job_len = ntohl(*reinterpret_cast<uint32_t*>(job_len_buf));
        assert(job_len > 0);

        auto job_words = kj::heapArray<capnp::word>(job_len / sizeof(capnp::word));
        readExact(*client_stream, reinterpret_cast<uint8_t*>(job_words.begin()), job_len).wait(waitScope);

        capnp::FlatArrayMessageReader job_reader(job_words);
        auto job_msg_read = job_reader.getRoot<stratum::capnp::StratumMessage>();
        assert(job_msg_read.isMiningJob());
        auto job_read = job_msg_read.getMiningJob();
        assert(job_read.getJobId() == 101);
        assert(job_read.getHeight() == 840000);
        std::cout << "  [PASS] Received framed MiningJob: height=" << job_read.getHeight() << std::endl;

        // 4. Client submits framed SubmitShare
        ::capnp::MallocMessageBuilder share_msg;
        auto share_root = share_msg.initRoot<stratum::capnp::StratumMessage>();
        auto submit = share_root.initSubmitShare();
        submit.setShareId(42);
        submit.setJobId(101);
        submit.setNonce(0x12345678);
        submit.setNtime(1700000000);
        submit.setVersion(0x20000000);

        auto share_words = capnp::messageToFlatArray(share_msg);
        auto share_bytes = share_words.asBytes();
        uint32_t share_len = static_cast<uint32_t>(share_bytes.size());
        uint32_t share_len_be = htonl(share_len);

        client_stream->write(&share_len_be, 4).wait(waitScope);
        client_stream->write(share_bytes.begin(), share_bytes.size()).wait(waitScope);

        // 5. Client receives framed ShareResponse
        uint8_t share_resp_len_buf[4];
        readExact(*client_stream, share_resp_len_buf, 4).wait(waitScope);
        uint32_t share_resp_len = ntohl(*reinterpret_cast<uint32_t*>(share_resp_len_buf));
        assert(share_resp_len > 0);

        auto share_resp_words = kj::heapArray<capnp::word>(share_resp_len / sizeof(capnp::word));
        readExact(*client_stream, reinterpret_cast<uint8_t*>(share_resp_words.begin()), share_resp_len).wait(waitScope);

        capnp::FlatArrayMessageReader share_resp_reader(share_resp_words);
        auto sresp_msg = share_resp_reader.getRoot<stratum::capnp::StratumMessage>();
        assert(sresp_msg.isShareResponse());
        auto sresp = sresp_msg.getShareResponse();
        assert(sresp.getShareId() == 42);
        assert(sresp.getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        std::cout << "  [PASS] Received framed ShareResponse: status=ACCEPTED" << std::endl;
    }

    std::cout << "  [PASS] TCP server lifecycle roundtrip completed." << std::endl;
}

void test_tcp_server_hashrate_cap() {
    std::cout << "[RUN] test_tcp_server_hashrate_cap..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    stratum_local::StratumTcpServer server(3332);
    // Cap pool at 1 TH/s
    server.setMaxHashrate(1000000000000ULL);

    auto pipe = io_context.provider->newTwoWayPipe();
    auto server_stream = kj::mv(pipe.ends[0]);
    auto client_stream = kj::mv(pipe.ends[1]);

    auto server_promise = server.acceptSession(kj::mv(server_stream)).eagerlyEvaluate(nullptr);

    // Client registers with 5 TH/s (exceeding 1 TH/s pool cap)
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("whale-miner");
        req.setUserAgent("Antminer/S19");
        req.setNominalHashRate(5000000000000ULL);

        auto words = capnp::messageToFlatArray(reg_msg);
        auto bytes = words.asBytes();
        uint32_t len = htonl(static_cast<uint32_t>(bytes.size()));

        client_stream->write(&len, 4).wait(waitScope);
        client_stream->write(bytes.begin(), bytes.size()).wait(waitScope);

        // Read RegisterResponse
        uint8_t resp_len_buf[4];
        readExact(*client_stream, resp_len_buf, 4).wait(waitScope);
        uint32_t resp_len = ntohl(*reinterpret_cast<uint32_t*>(resp_len_buf));
        assert(resp_len > 0);

        auto resp_words = kj::heapArray<capnp::word>(resp_len / sizeof(capnp::word));
        readExact(*client_stream, reinterpret_cast<uint8_t*>(resp_words.begin()), resp_len).wait(waitScope);

        capnp::FlatArrayMessageReader resp_reader(resp_words);
        auto msg = resp_reader.getRoot<stratum::capnp::StratumMessage>();
        assert(msg.isRegisterResponse());
        auto resp = msg.getRegisterResponse();
        assert(resp.getStatus() == stratum::capnp::RegisterStatus::REJECTED);
        assert(std::string(resp.getRejectReason().cStr()) == "nominal-hashrate-exceeds-pool-cap");
        std::cout << "  [PASS] Excessive nominal hashrate rejected by pool cap" << std::endl;
    }
}

int main() {
    test_tcp_server_lifecycle();
    test_tcp_server_hashrate_cap();
    std::cout << "[SUCCESS] test_tcp_server completed successfully." << std::endl;
    return 0;
}
