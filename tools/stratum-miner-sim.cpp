#include "proto/stratum.capnp.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"
#include "stratum-local/endpoint.h"
#include "stratum-local/prefix_slicer.h"
#include "stratum-local/framing.h"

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

    std::vector<uint8_t> session_extranonce;
    try {
        auto session_info = stratum_local::performUpstreamRegistration(
            *stream,
            "MINER",
            {
                .user_identity = identity,
                .nominal_hashrate = 500000000000ULL,
                .user_agent = "Bitaxe Ultra Regtest",
                .expected_magic = expected_magic
            }
        ).wait(waitScope);
        session_extranonce = std::move(session_info.session_extranonce);
    } catch (const kj::Exception& e) {
        std::cerr << "[MINER ERROR] Registration failed: " << e.getDescription().cStr() << std::endl;
        return 1;
    }

    // 2. Receive initial framed SetTarget
    {
        auto words = stratum_local::readFrame(*stream).wait(waitScope);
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

    // 3. Receive framed MiningJob
    uint32_t job_id = 0;
    uint32_t version = 0;
    uint32_t ntime = 0;
    uint64_t unallocated_reward = 0;
    uint32_t cb_weight_budget = 0;
    {
        auto words = stratum_local::readFrame(*stream).wait(waitScope);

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

        std::vector<uint8_t> miner_extranonce = session_extranonce;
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

        stratum_local::writeFrame(*stream, share_msg).wait(waitScope);
        std::cout << "[MINER] Submitted share #1 for job_id=" << job_id << " nonce=0x12345678 (miner_vout_count=" << miner_vout_count << ")" << std::endl;
    }

    // 5. Receive ShareResponse
    {
        while (true) {
            auto words = stratum_local::readFrame(*stream).wait(waitScope);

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
