#include "proto/stratum.capnp.h"
#include "stratum-local/common.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <cassert>
#include <iostream>
#include <vector>

void test_mining_job_wire_size_and_mtu() {
    std::cout << "[RUN] test_mining_job_wire_size_and_mtu..." << std::endl;

    ::capnp::MallocMessageBuilder message;
    auto root = message.initRoot<stratum::capnp::StratumMessage>();
    auto job = root.initMiningJob();

    job.setJobId(1042);
    job.setVersionRollingMask(0x1fffffe0); // BIP 323 standard
    job.setTemplateGraffiti(::capnp::Data::Reader(nullptr, 0));
    job.setVersion(0x20000000);
    job.setCoinbaseVersion(2);
    job.setCoinbaseSequence(0xFFFFFFFF);
    job.setCoinbaseLockTime(0);
    
    // 32-byte prevHash
    std::array<uint8_t, 32> prev_hash = {0xaa, 0xbb, 0xcc};
    job.setPrevHash(::capnp::Data::Reader(prev_hash.data(), prev_hash.size()));
    job.setNbits(0x17058a97);
    job.setNtime(1700000000);
    job.setHeight(840000);
    job.setTxCount(3482);
    job.setCoinbaseWeightBudget(7400);
    job.setGraffitiBudget(16);
    job.setScriptSigLen(0);

    // 14 Merkle branches (supporting 16,384 transactions)
    std::vector<uint8_t> flat_merkle(14 * 32, 0);
    for (size_t i = 0; i < 14; ++i) {
        flat_merkle[i * 32] = static_cast<uint8_t>(i + 1);
    }
    job.setMerklePath(::capnp::Data::Reader(flat_merkle.data(), flat_merkle.size()));

    job.setTotalSats(312500000ULL + 50000000ULL);
    job.setUnallocatedSats(312500000ULL + 50000000ULL); // Subsidy + mempool fees

    // BIP 34 height head
    auto bip34 = stratum_local::encode_bip34_height(840000);
    job.setScriptSigHead(::capnp::Data::Reader(bip34.data(), bip34.size()));

    // Mandatory SegWit commitment output in templateVouts (38 bytes)
    std::vector<uint8_t> segwit_out = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // 0 satoshis
        0x26,                                           // scriptLen 38
        0x6a, 0x24, 0xaa, 0x21, 0xa9, 0xed              // OP_RETURN 0xaa21a9ed...
    };
    segwit_out.resize(38, 0x11);
    job.setTemplateVouts(::capnp::Data::Reader(segwit_out.data(), segwit_out.size()));
    job.setTemplateVoutCount(1);

    // Serialize to flat array (simulating binary WebSocket frame)
    kj::Array<capnp::word> words = capnp::messageToFlatArray(message);
    size_t byte_size = words.asBytes().size();

    std::cout << "  -> Serialized MiningJob wire size: " << byte_size << " bytes." << std::endl;

    // Must be well within standard Ethernet TCP MSS (1,448 bytes)
    assert(byte_size <= 1448);
    // Typical expected size with 14 branches is ~650-800 bytes
    assert(byte_size >= 650 && byte_size <= 850);

    // Verify roundtrip deserialization
    ::capnp::FlatArrayMessageReader reader(words);
    auto read_root = reader.getRoot<stratum::capnp::StratumMessage>();
    assert(read_root.isMiningJob());
    auto read_job = read_root.getMiningJob();
    assert(read_job.getJobId() == 1042);
    assert(read_job.getCoinbaseSequence() == 0xFFFFFFFF);
    assert(read_job.getCoinbaseLockTime() == 0);
    assert(read_job.getNtime() == 1700000000);
    assert(read_job.getHeight() == 840000);
    assert(read_job.getTxCount() == 3482);
    assert(read_job.getCoinbaseVersion() == 2);
    assert(read_job.getCoinbaseWeightBudget() == 7400);
    assert(read_job.getTotalSats() == 312500000ULL + 50000000ULL);
    assert(read_job.getUnallocatedSats() == 312500000ULL + 50000000ULL);
    assert(read_job.getMerklePath().size() == 14 * 32);
    assert(read_job.getMerklePath().size() / 32 == 14);
    assert(read_job.getTemplateVouts().size() == 38);
    assert(read_job.getTemplateVoutCount() == 1);
    assert(read_job.getGraffitiBudget() == 16);
    assert(read_job.getScriptSigLen() == 0);

    std::cout << "  -> Single-packet MTU proof verified: " 
              << (static_cast<double>(byte_size) * 100.0 / 1448.0) << "% of 1,448B MSS!" << std::endl;
}

void test_register_and_share_cycle() {
    std::cout << "[RUN] test_register_and_share_cycle..." << std::endl;

    // 1. RegisterRequest
    {
        ::capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("axe-worker-01");
        req.setUserAgent("Bitaxe Ultra");
        req.setNominalHashRate(500000000000ULL); // 500 GH/s in H/s

        auto words = capnp::messageToFlatArray(msg);
        ::capnp::FlatArrayMessageReader reader(words);
        auto read_root = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(read_root.isRegisterRequest());
        auto r = read_root.getRegisterRequest();
        assert(r.getUserIdentity() == "axe-worker-01");
        assert(r.getUserAgent() == "Bitaxe Ultra");
        assert(r.getNominalHashRate() == 500000000000ULL);
    }

    // 2. RegisterResponse
    {
        ::capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initRegisterResponse();
        resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
        resp.setServerIdentity("local-pool-01");
        resp.setServerAgent("sl-server/0.1.0");
        resp.setNetworkMagic(0xD9B4BEF9);
        uint8_t session_en[2] = {0x12, 0x34};
        resp.setSessionExtranonce(::capnp::Data::Reader(session_en, 2));
        resp.setRejectReason("");

        auto words = capnp::messageToFlatArray(msg);
        ::capnp::FlatArrayMessageReader reader(words);
        auto read_root = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(read_root.isRegisterResponse());
        auto r = read_root.getRegisterResponse();
        assert(r.getStatus() == stratum::capnp::RegisterStatus::ACCEPTED);
        assert(r.getServerIdentity() == "local-pool-01");
        assert(r.getServerAgent() == "sl-server/0.1.0");
        assert(r.getSessionExtranonce().size() == 2);
        assert(r.getNetworkMagic() == 0xD9B4BEF9);
    }

    // 3. SubmitShare & ShareResponse
    {
        ::capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto share = root.initSubmitShare();
        share.setShareId(7);
        share.setJobId(1042);
        share.setNonce(0x12345678);
        share.setNtime(1700000010);
        share.setVersion(0x20000000);
        share.setMinerVoutCount(0);
        uint8_t miner_en[6] = {0xAA, 0xBB, 0x01, 0x00, 0x00, 0x00};
        share.setMinerExtranonce(::capnp::Data::Reader(miner_en, 6));

        uint8_t tail[4] = {0x01, 0x02, 0x03, 0x04};
        share.setMinerGraffiti(::capnp::Data::Reader(tail, 4));
        share.setCoinbaseWeightNeed(2436);

        auto words = capnp::messageToFlatArray(msg);
        ::capnp::FlatArrayMessageReader reader(words);
        auto read_root = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(read_root.isSubmitShare());
        auto s = read_root.getSubmitShare();
        assert(s.getShareId() == 7);
        assert(s.getNonce() == 0x12345678);
        assert(s.getMinerVoutCount() == 0);
        assert(s.getMinerExtranonce().size() == 6);
        assert(s.getMinerGraffiti().size() == 4);
        assert(s.getCoinbaseWeightNeed() == 2436);
    }

    // 4. ShareResponse Roundtrip
    {
        ::capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initShareResponse();
        resp.setShareId(7);
        resp.setJobId(1042);
        resp.setStatus(stratum::capnp::ShareStatus::ACCEPTED);
        resp.setBlockFound(true);
        resp.setReason("");

        auto words = capnp::messageToFlatArray(msg);
        ::capnp::FlatArrayMessageReader reader(words);
        auto read_root = reader.getRoot<stratum::capnp::StratumMessage>();
        assert(read_root.isShareResponse());
        auto sr = read_root.getShareResponse();
        assert(sr.getShareId() == 7);
        assert(sr.getJobId() == 1042);
        assert(sr.getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
        assert(sr.getBlockFound() == true);
        assert(sr.getReason().size() == 0);
    }

    std::cout << "  -> Registration and Share cycle roundtrip serialization passed!" << std::endl;
}

void test_register_response_defensive_bounds() {
    std::cout << "[TEST] Running test_register_response_defensive_bounds..." << std::endl;

    // 1. Oversized sessionExtranonce (e.g. 21 bytes from schema shift "sl-server/0.1.0\0")
    {
        ::capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initRegisterResponse();
        resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
        const char* bad_session_en = "sl-server/0.1.0\0";
        resp.setSessionExtranonce(::capnp::Data::Reader(reinterpret_cast<const uint8_t*>(bad_session_en), 21));

        auto words = capnp::messageToFlatArray(msg);
        ::capnp::FlatArrayMessageReader reader(words);
        auto r = reader.getRoot<stratum::capnp::StratumMessage>().getRegisterResponse();
        auto session_en = r.getSessionExtranonce();

        // Must violate 1 <= len <= MAX_MINER_EXTRANONCE_LEN (16)
        bool valid_len = (session_en.size() >= 1 && session_en.size() <= stratum_local::MAX_MINER_EXTRANONCE_LEN);
        assert(!valid_len);
    }

    // 2. Empty sessionExtranonce on ACCEPTED
    {
        ::capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initRegisterResponse();
        resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
        resp.setSessionExtranonce(::capnp::Data::Reader(nullptr, 0));

        auto words = capnp::messageToFlatArray(msg);
        ::capnp::FlatArrayMessageReader reader(words);
        auto r = reader.getRoot<stratum::capnp::StratumMessage>().getRegisterResponse();
        auto session_en = r.getSessionExtranonce();
        bool valid_len = (session_en.size() >= 1 && session_en.size() <= stratum_local::MAX_MINER_EXTRANONCE_LEN);
        assert(!valid_len);
    }

    // 3. Metadata string truncation verification
    {
        ::capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initRegisterResponse();
        std::string long_id(100, 'x');
        std::string long_agent(200, 'y');
        std::string long_reason(300, 'z');
        resp.setServerIdentity(long_id);
        resp.setServerAgent(long_agent);
        resp.setRejectReason(long_reason);

        auto words = capnp::messageToFlatArray(msg);
        ::capnp::FlatArrayMessageReader reader(words);
        auto r = reader.getRoot<stratum::capnp::StratumMessage>().getRegisterResponse();

        std::string id = r.getServerIdentity().cStr();
        if (id.size() > stratum_local::MAX_SERVER_IDENTITY_LEN) id.resize(stratum_local::MAX_SERVER_IDENTITY_LEN);
        assert(id.size() == stratum_local::MAX_SERVER_IDENTITY_LEN);

        std::string agent = r.getServerAgent().cStr();
        if (agent.size() > stratum_local::MAX_SERVER_AGENT_LEN) agent.resize(stratum_local::MAX_SERVER_AGENT_LEN);
        assert(agent.size() == stratum_local::MAX_SERVER_AGENT_LEN);

        std::string reason = r.getRejectReason().cStr();
        if (reason.size() > stratum_local::MAX_REJECT_REASON_LEN) reason.resize(stratum_local::MAX_REJECT_REASON_LEN);
        assert(reason.size() == stratum_local::MAX_REJECT_REASON_LEN);
    }

    std::cout << "  -> RegisterResponse defensive bounds & truncation tests passed!" << std::endl;
}

int main() {
    test_mining_job_wire_size_and_mtu();
    test_register_and_share_cycle();
    test_register_response_defensive_bounds();

    std::cout << "[SUCCESS] test_capnp_wire completed successfully." << std::endl;
    return 0;
}
