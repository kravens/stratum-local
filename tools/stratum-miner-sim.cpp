#include "proto/stratum.capnp.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"
#include "stratum-local/endpoint.h"
#include "stratum-local/prefix_slicer.h"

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
    std::string endpoint_uri = "stratum-local://127.0.0.1:3332";
    std::string identity = "sim_miner_01";
    uint32_t expected_magic = 0;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--port" && i + 1 < argc) {
            endpoint_uri = "stratum-local://127.0.0.1:" + std::string(argv[++i]);
        } else if (arg.rfind("--port=", 0) == 0) {
            endpoint_uri = "stratum-local://127.0.0.1:" + arg.substr(7);
        } else if (arg == "--endpoint" && i + 1 < argc) {
            endpoint_uri = argv[++i];
        } else if (arg.rfind("--endpoint=", 0) == 0) {
            endpoint_uri = arg.substr(11);
        } else if (arg == "--worker" && i + 1 < argc) {
            identity = argv[++i];
        } else if (arg.rfind("--worker=", 0) == 0) {
            identity = arg.substr(9);
        } else if (arg == "--magic" && i + 1 < argc) {
            stratum_local::parse_magic(argv[++i], expected_magic);
        } else if (arg.rfind("--magic=", 0) == 0) {
            stratum_local::parse_magic(arg.substr(8), expected_magic);
        }
    }

    auto ioContext = kj::setupAsyncIo();
    auto& waitScope = ioContext.waitScope;

    auto ep = stratum_local::Endpoint::parse(endpoint_uri, 3332);
    std::cout << "[MINER] Connecting to " << ep.to_string() << "..." << std::endl;
    auto stream = ep.connect(ioContext).wait(waitScope);
    std::cout << "[MINER] Connection established!" << std::endl;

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

    std::vector<uint8_t> extranonce1;

    // 2. Receive framed RegisterResponse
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
        stratum_local::ValidatedRegisterResponse vrr;
        std::string val_err;
        if (!stratum_local::MessageValidator::validateRegisterResponse(resp, vrr, val_err)) {
            std::cerr << "[MINER ERROR] Invalid RegisterResponse: " << val_err << std::endl;
            return 1;
        }
        std::string server_identity = std::move(vrr.server_identity);
        std::string server_agent = std::move(vrr.server_agent);
        if (vrr.status != stratum::capnp::RegisterStatus::ACCEPTED) {
            std::cerr << "[MINER ERROR] Server rejected registration: " << vrr.reject_reason << std::endl;
            return 1;
        }
        uint32_t magic = vrr.network_magic;
        if (expected_magic != 0 && magic != expected_magic) {
            std::cerr << "[MINER ERROR] Upstream networkMagic mismatch! Expected 0x"
                      << std::hex << expected_magic << " but server returned 0x" << magic << std::dec << std::endl;
            return 1;
        }
        extranonce1 = std::move(vrr.session_extranonce);
        std::cout << "[MINER] Registered successfully:"
                  << " status=" << static_cast<int>(vrr.status)
                  << (!server_identity.empty() ? (" serverIdentity=" + server_identity) : "")
                  << (!server_agent.empty() ? (" serverAgent=" + server_agent) : "")
                  << " networkMagic=0x" << std::hex << magic << std::dec
                  << " sessionExtranonce len=" << extranonce1.size() << std::endl;
    }

    // 3. Receive initial framed SetTarget
    {
        uint8_t len_buf[4];
        readExact(*stream, len_buf, 4).wait(waitScope);
        uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(len_buf));

        auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
        readExact(*stream, reinterpret_cast<uint8_t*>(words.begin()), length).wait(waitScope);

        capnp::FlatArrayMessageReader reader(words);
        auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
        if (!msg.isSetTarget()) {
            std::cerr << "[MINER ERROR] Expected SetTarget, got: " << static_cast<int>(msg.which()) << std::endl;
            return 1;
        }

        auto st = msg.getSetTarget();
        stratum_local::ValidatedSetTarget vst;
        std::string err;
        if (!stratum_local::MessageValidator::validateSetTarget(st, vst, err)) {
            std::cerr << "[MINER ERROR] Invalid SetTarget: " << err << std::endl;
            return 1;
        }
        std::cout << "[MINER] Received initial SetTarget: target_len=" << vst.target.size() << std::endl;
    }

    // 4. Receive framed MiningJob
    uint32_t job_id = 0;
    uint32_t version = 0;
    uint32_t ntime = 0;
    uint64_t unallocated_reward = 0;
    uint32_t cb_weight_budget = 0;
    {
        uint8_t len_buf[4];
        readExact(*stream, len_buf, 4).wait(waitScope);
        uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(len_buf));

        auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
        readExact(*stream, reinterpret_cast<uint8_t*>(words.begin()), length).wait(waitScope);

        capnp::FlatArrayMessageReader reader(words);
        stratum::capnp::StratumMessage::Reader msg;
        std::string val_err;
        if (!stratum_local::MessageValidator::validateReader(reader, msg, val_err)) {
            std::cerr << "[MINER ERROR] Invalid message from server: " << val_err << std::endl;
            return 1;
        }
        if (!msg.isMiningJob()) {
            std::cerr << "[MINER ERROR] Expected MiningJob, got: " << static_cast<int>(msg.which()) << std::endl;
            return 1;
        }

        auto job = msg.getMiningJob();
        job_id = job.getJobId();
        version = job.getVersion();
        ntime = job.getNtime();
        unallocated_reward = job.getUnallocatedSats();
        cb_weight_budget = job.getCoinbaseWeightBudget();

        // A miner that builds custom payouts must verify the reward split before hashing.
        uint64_t total_sats = job.getTotalSats();
        auto template_vouts = job.getTemplateVouts();
        uint16_t template_vout_count = job.getTemplateVoutCount();
        uint64_t template_sum = 0;
        size_t offset = 0;
        bool parse_ok = true;
        for (uint16_t i = 0; i < template_vout_count; ++i) {
            if (offset + 8 > template_vouts.size()) { parse_ok = false; break; }
            uint64_t value = 0;
            for (size_t b = 0; b < 8; ++b) {
                value |= static_cast<uint64_t>(template_vouts[offset + b]) << (8 * b);
            }
            offset += 8;

            uint64_t spk_len = 0;
            size_t cs_len = 0;
            std::span<const uint8_t> remaining(
                reinterpret_cast<const uint8_t*>(template_vouts.begin()) + offset,
                template_vouts.size() - offset);
            if (!stratum_local::read_compact_size(remaining, spk_len, cs_len)) {
                parse_ok = false;
                break;
            }
            offset += cs_len;
            if (offset + spk_len > template_vouts.size()) { parse_ok = false; break; }
            offset += spk_len;
            template_sum += value;
        }
        if (!parse_ok || offset != template_vouts.size() ||
            unallocated_reward > total_sats ||
            unallocated_reward + template_sum != total_sats) {
            std::cerr << "[MINER ERROR] MiningJob reward invariant violated "
                      << "(unallocatedSats=" << unallocated_reward
                      << " + templateVouts=" << template_sum
                      << " != totalSats=" << total_sats << "); refusing to hash" << std::endl;
            return 1;
        }

        std::cout << "[MINER] Received MiningJob: job_id=" << job_id
                  << " height=" << job.getHeight()
                  << " merkle_branches=" << (job.getMerklePath().size() / 32)
                  << " unallocatedSats=" << unallocated_reward << " sats"
                  << " coinbaseWeightBudget=" << cb_weight_budget << " WU" << std::endl;
    }

    // 5. Submit Proof-of-Work Solution Share
    {
        ::capnp::MallocMessageBuilder share_msg;
        auto root = share_msg.initRoot<stratum::capnp::StratumMessage>();
        auto submit = root.initSubmitShare();
        submit.setShareId(1);
        submit.setJobId(job_id);
        submit.setNonce(0x12345678);
        submit.setNtime(ntime);
        submit.setVersion(version);

        std::vector<uint8_t> miner_extranonce = extranonce1;
        miner_extranonce.push_back(0x01);
        miner_extranonce.push_back(0x02);
        miner_extranonce.push_back(0x03);
        miner_extranonce.push_back(0x04);
        submit.setMinerExtranonce(capnp::Data::Reader(miner_extranonce.data(), miner_extranonce.size()));
        submit.setMinerGraffiti(kj::arrayPtr(static_cast<const capnp::byte*>(nullptr), 0));

        std::vector<uint8_t> miner_vouts;
        uint16_t miner_vout_count = 0;
        if (unallocated_reward > 0) {
            miner_vout_count = 1;
            miner_vouts.resize(31);
            for (size_t i = 0; i < 8; ++i) {
                miner_vouts[i] = static_cast<uint8_t>((unallocated_reward >> (8 * i)) & 0xFF);
            }
            miner_vouts[8] = 22; // CompactSize scriptPubKey length (22 bytes)
            miner_vouts[9] = 0x00; // OP_0
            miner_vouts[10] = 0x14; // PUSH 20
            for (size_t i = 0; i < 20; ++i) {
                miner_vouts[11 + i] = 0x42; // dummy pubkeyhash
            }
        }

        // Verify coinbase weight budget invariant: (len(miner_extranonce) + len(miner_graffiti) + len(minerVouts)) * 4 <= cb_weight_budget
        size_t additions_wu = (miner_extranonce.size() + 0 + miner_vouts.size()) * 4;
        if (additions_wu > cb_weight_budget) {
            std::cerr << "[MINER ERROR] Candidate additions weight " << additions_wu
                      << " WU exceeds coinbaseWeightBudget " << cb_weight_budget << " WU" << std::endl;
            return 1;
        }

        submit.setMinerVoutCount(miner_vout_count);
        if (!miner_vouts.empty()) {
            submit.setMinerVouts(kj::arrayPtr(reinterpret_cast<const capnp::byte*>(miner_vouts.data()), miner_vouts.size()));
        }

        writeFrame(*stream, share_msg).wait(waitScope);
        std::cout << "[MINER] Submitted share #1 for job_id=" << job_id << " nonce=0x12345678 (miner_vout_count=" << miner_vout_count << ")" << std::endl;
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
            stratum::capnp::StratumMessage::Reader msg;
            std::string val_err;
            if (!stratum_local::MessageValidator::validateReader(reader, msg, val_err)) {
                std::cerr << "[MINER ERROR] Invalid message from server: " << val_err << std::endl;
                return 1;
            }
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
            std::string reason_str = resp.hasReason() ? resp.getReason().cStr() : "";
            std::cout << "[MINER] Received ShareResponse: status=" << static_cast<int>(resp.getStatus())
                      << " reason=" << reason_str
                      << " blockFound=" << (resp.getBlockFound() ? "true" : "false") << std::endl;
            break;
        }
    }

    std::cout << "[MINER] Share cycle successfully completed." << std::endl;
    return 0;
}
