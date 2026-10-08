#include "proto/stratum.capnp.h"
#include "stratum-local/common.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>
#include <arpa/inet.h>

#include <iostream>
#include <string>
#include <vector>
#include <cstring>

namespace {

kj::Promise<void> readExact(kj::AsyncInputStream& stream, uint8_t* buffer, size_t remaining) {
    return stream.read(buffer, 1, remaining).then([&stream, buffer, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Server disconnected unexpectedly");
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

} // anonymous namespace

int main(int argc, char* argv[]) {
    uint16_t tcp_port = 8336;
    std::string identity = "sim_miner_01";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--port" || arg == "--tcp-port" || arg == "--ws-port") && i + 1 < argc) {
            tcp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg.rfind("--port=", 0) == 0) {
            tcp_port = static_cast<uint16_t>(std::stoi(arg.substr(7)));
        } else if (arg.rfind("--tcp-port=", 0) == 0) {
            tcp_port = static_cast<uint16_t>(std::stoi(arg.substr(11)));
        } else if (arg.rfind("--ws-port=", 0) == 0) {
            tcp_port = static_cast<uint16_t>(std::stoi(arg.substr(10)));
        } else if (arg == "--worker" && i + 1 < argc) {
            identity = argv[++i];
        }
    }

    auto ioContext = kj::setupAsyncIo();
    auto& waitScope = ioContext.waitScope;
    auto& network = ioContext.provider->getNetwork();

    std::cout << "[MINER] Connecting via Direct Framed TCP to 127.0.0.1:" << tcp_port << "..." << std::endl;
    auto addr = network.parseAddress("127.0.0.1", tcp_port).wait(waitScope);
    auto stream = addr->connect().wait(waitScope);
    std::cout << "[MINER] TCP connection established!" << std::endl;

    // 1. Send framed RegisterRequest (BIP Section 9.1: 4-byte BE length + Cap'n Proto)
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto reg_req = root.initRegisterRequest();
        reg_req.setUserIdentity(identity);
        reg_req.setNominalHashRate(500e9f);
        reg_req.setUserAgent("Bitaxe Ultra Regtest");

        writeFrame(*stream, reg_msg).wait(waitScope);
        std::cout << "[MINER] Sent RegisterRequest for worker: " << identity << std::endl;
    }

    // 2. Receive framed RegisterResponse
    uint32_t session_id = 0;
    {
        uint8_t len_buf[4];
        readExact(*stream, len_buf, 4).wait(waitScope);
        uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(len_buf));

        auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
        readExact(*stream, reinterpret_cast<uint8_t*>(words.begin()), length).wait(waitScope);

        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        if (!msg.isRegisterResponse()) {
            std::cerr << "[MINER ERROR] Expected RegisterResponse, got: " << static_cast<int>(msg.which()) << std::endl;
            return 1;
        }

        auto resp = msg.getRegisterResponse();
        session_id = resp.getSessionId();
        std::cout << "[MINER] Registered successfully: session_id=" << session_id
                  << " status=" << static_cast<int>(resp.getStatus())
                  << " body_len=" << resp.getScriptSigBody().size() << std::endl;
    }

    // 3. Receive framed MiningJob
    uint64_t job_id = 0;
    uint32_t version = 0;
    uint32_t ntime = 0;
    uint64_t unallocated_reward = 0;
    {
        uint8_t len_buf[4];
        readExact(*stream, len_buf, 4).wait(waitScope);
        uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(len_buf));

        auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
        readExact(*stream, reinterpret_cast<uint8_t*>(words.begin()), length).wait(waitScope);

        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        if (!msg.isMiningJob()) {
            std::cerr << "[MINER ERROR] Expected MiningJob, got: " << static_cast<int>(msg.which()) << std::endl;
            return 1;
        }

        auto job = msg.getMiningJob();
        job_id = job.getJobId();
        version = job.getVersion();
        ntime = job.getNtime();
        unallocated_reward = job.getUnallocatedRewardSats();

        uint32_t cb_weight_budget = job.getCoinbaseWeightBudget();
        if (cb_weight_budget == 0) cb_weight_budget = 4000;

        std::cout << "[MINER] Received MiningJob: job_id=" << job_id
                  << " height=" << job.getHeight()
                  << " merkle_branches=" << job.getMerklePath().size()
                  << " unallocatedReward=" << unallocated_reward << " sats"
                  << " coinbaseWeightBudget=" << cb_weight_budget << " WU" << std::endl;
    }

    // 4. Submit Proof-of-Work Solution Share
    {
        ::capnp::MallocMessageBuilder share_msg;
        auto root = share_msg.initRoot<stratum::capnp::StratumMessage>();
        auto submit = root.initSubmitShare();
        submit.setShareId(1);
        submit.setJobId(job_id);
        submit.setNonce(0x12345678);
        submit.setNtime(ntime);
        submit.setVersion(version);

        std::vector<uint8_t> script_sig_tail = {0x01, 0x02, 0x03, 0x04};
        submit.setScriptSigTail(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(script_sig_tail.data()), script_sig_tail.size()));

        std::vector<std::vector<uint8_t>> payout_outs;
        if (unallocated_reward > 0) {
            std::vector<uint8_t> out(31);
            for (size_t i = 0; i < 8; ++i) {
                out[i] = static_cast<uint8_t>((unallocated_reward >> (8 * i)) & 0xFF);
            }
            out[8] = 22; // CompactSize scriptPubKey length (22 bytes)
            out[9] = 0x00; // OP_0
            out[10] = 0x14; // PUSH 20
            for (size_t i = 0; i < 20; ++i) {
                out[11 + i] = 0x42; // dummy pubkeyhash
            }
            payout_outs.push_back(std::move(out));
        }

        auto payouts = submit.initPayoutOutputs(static_cast<uint32_t>(payout_outs.size()));
        for (uint32_t i = 0; i < payout_outs.size(); ++i) {
            payouts.set(i, kj::arrayPtr(reinterpret_cast<const capnp::byte*>(payout_outs[i].data()), payout_outs[i].size()));
        }

        writeFrame(*stream, share_msg).wait(waitScope);
        std::cout << "[MINER] Submitted share #1 for job_id=" << job_id << " nonce=0x12345678 (payouts=" << payout_outs.size() << ")" << std::endl;
    }

    // 5. Receive ShareResponse
    {
        while (true) {
            uint8_t len_buf[4];
            readExact(*stream, len_buf, 4).wait(waitScope);
            uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(len_buf));

            auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
            readExact(*stream, reinterpret_cast<uint8_t*>(words.begin()), length).wait(waitScope);

            capnp::FlatArrayMessageReader reader(words);
            auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
            if (msg.isSetTarget()) {
                auto target = msg.getSetTarget().getTarget();
                std::cout << "[MINER] Received SetTarget frame: len=" << target.size() << std::endl;
                continue;
            }
            if (!msg.isShareResponse()) {
                std::cerr << "[MINER ERROR] Expected ShareResponse, got: " << static_cast<int>(msg.which()) << std::endl;
                return 1;
            }

            auto resp = msg.getShareResponse();
            std::cout << "[MINER] Received ShareResponse: status=" << static_cast<int>(resp.getStatus())
                      << " reason=" << resp.getReason().cStr()
                      << " blockFound=" << (resp.getBlockFound() ? "true" : "false") << std::endl;
            break;
        }
    }

    std::cout << "[MINER] Share cycle successfully completed." << std::endl;
    return 0;
}
