#include "stratum-local/meta_enricher.h"
#include "stratum-local/json_codec.h"
#include <iostream>
#include <cassert>
#include <cstring>
#include <array>

using namespace stratum_local;

void test_hash_inversion() {
    MetaEnricher enricher;
    // Test Vector 3 prevHash in wire order:
    // ab 94 84 91 07 12 65 ad 55 23 51 d0 ad 62 57 45 66 8d a5 4b 01 72 01 00 00 00 00 00 00 00 00 00
    uint8_t wire[32] = {
        0xab, 0x94, 0x84, 0x91, 0x07, 0x12, 0x65, 0xad,
        0x55, 0x23, 0x51, 0xd0, 0xad, 0x62, 0x57, 0x45,
        0x66, 0x8d, 0xa5, 0x4b, 0x01, 0x72, 0x01, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };

    std::string rpc_hash = enricher.toRpcDisplayHash(kj::arrayPtr(wire, sizeof(wire)));
    assert(rpc_hash == "0000000000000000000172014ba58d66455762add0512355ad651207918494ab");
    std::cout << "[PASS] test_hash_inversion" << std::endl;
}

void test_helpers() {
    MetaEnricher enricher;
    // ISO 8601 formatting for 1700000000
    std::string iso = enricher.formatIsoTimestamp(1700000000);
    assert(iso == "2023-11-14T22:13:20Z");

    // BTC amount formatting
    std::string btc = enricher.formatBtcAmount(312500000);
    assert(btc == "3.12500000");

    std::string zero_btc = enricher.formatBtcAmount(0);
    assert(zero_btc == "0.00000000");

    // Network difficulty
    std::string diff_str = enricher.formatNetworkDifficulty(386247319);
    assert(diff_str.find("T") != std::string::npos);

    std::cout << "[PASS] test_helpers" << std::endl;
}

void test_parse_tx_out() {
    MetaEnricher enricher(false, "bc");

    // 1. Witness commitment output:
    // Value: 0 sats (8 bytes 00)
    // ScriptLen: 0x26 = 38 bytes
    // Script: 6a 24 aa 21 a9 ed <32 bytes commitment ending in deadbeef>
    const char* txout_hex = "0000000000000000266a24aa21a9ed00000000000000000000000000000000000000000000000000000000deadbeef";
    std::vector<uint8_t> txout = from_hex_string(
        kj::arrayPtr(txout_hex, strlen(txout_hex))
    );

    auto decoded = enricher.parseTxOut(txout.data(), txout.size());
    assert(decoded.type == "witnessCommitment");
    assert(decoded.value_sats == 0);
    assert(decoded.value_btc == "0.00000000");
    assert(decoded.commitment == "00000000000000000000000000000000000000000000000000000000deadbeef");

    // 2. Generic OP_RETURN with printable ASCII direct push ("Hello") -> decoded in commitment
    // Script: 6a 05 48 65 6c 6c 6f (7 bytes)
    {
        const char* opret_ascii_hex = "0000000000000000076a0548656c6c6f";
        auto raw = from_hex_string(kj::arrayPtr(opret_ascii_hex, strlen(opret_ascii_hex)));
        auto d = enricher.parseTxOut(raw.data(), raw.size());
        assert(d.type == "op_return");
        assert(d.commitment == "Hello");
    }

    // 3. Generic OP_RETURN with OP_PUSHDATA1 printable ASCII (76 bytes of 'A')
    {
        std::vector<uint8_t> raw(8, 0x00); // 0 sats
        raw.push_back(79); // script len: 6a + 4c + 4c + 76
        raw.push_back(0x6a);
        raw.push_back(0x4c);
        raw.push_back(76);
        raw.insert(raw.end(), 76, 'A');
        auto d = enricher.parseTxOut(raw.data(), raw.size());
        assert(d.type == "op_return");
        assert(d.commitment == std::string(76, 'A'));
    }

    // 4. Generic OP_RETURN with non-printable binary payload falls back to hex in commitment
    {
        const char* opret_bin_hex = "0000000000000000066a04deadbeef";
        auto raw = from_hex_string(kj::arrayPtr(opret_bin_hex, strlen(opret_bin_hex)));
        auto d = enricher.parseTxOut(raw.data(), raw.size());
        assert(d.type == "op_return");
        assert(d.commitment == "04deadbeef");
    }

    std::cout << "[PASS] test_parse_tx_out" << std::endl;
}

void test_enrich_mining_job() {
    MetaEnricher enricher(false, "bc");
    JsonTranscoder transcoder;

    capnp::MallocMessageBuilder builder;
    auto root = builder.initRoot<stratum::capnp::StratumMessage>();
    auto job = root.initMiningJob();
    job.setJobId(101);
    job.setVersionRollingMask(0x1fffffe0);
    job.setCoinbaseSequence(0xFFFFFFFF);
    job.setCoinbaseLockTime(0);
    job.setVersion(0x20000000);
    uint8_t wire[32] = {
        0xab, 0x94, 0x84, 0x91, 0x07, 0x12, 0x65, 0xad,
        0x55, 0x23, 0x51, 0xd0, 0xad, 0x62, 0x57, 0x45,
        0x66, 0x8d, 0xa5, 0x4b, 0x01, 0x72, 0x01, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    job.setPrevHash(capnp::Data::Reader(wire, 32));
    job.setNbits(386247319);
    job.setNtime(1700000000);
    job.setHeight(840000);
    job.setTotalSats(362500000); // 3.625 BTC
    job.setUnallocatedSats(362500000);

    const char* txout_hex = "0000000000000000266a24aa21a9ed0000000000000000000000000000000000000000000000000000000000000000";
    std::vector<uint8_t> txout = from_hex_string(
        kj::arrayPtr(txout_hex, strlen(txout_hex))
    );
    job.setTemplateVouts(capnp::Data::Reader(txout.data(), static_cast<uint32_t>(txout.size())));
    job.setTemplateVoutCount(1);

    kj::String base_json = transcoder.encodeMessage(root.asReader());
    std::string enriched = enricher.enrichMiningJobJson(job.asReader(), base_json.cStr());

    assert(enriched.find("\"_meta\":{") != std::string::npos);
    assert(enriched.find("\"blockHash\":\"0000000000000000000172014ba58d66455762add0512355ad651207918494ab\"") != std::string::npos);
    assert(enriched.find("\"versionHex\":\"0x20000000\"") != std::string::npos);
    assert(enriched.find("\"versionRollingMaskHex\":\"0x1fffffe0\"") != std::string::npos);
    assert(enriched.find("\"ntimeIso\":\"2023-11-14T22:13:20Z\"") != std::string::npos);
    assert(enriched.find("\"totalRewardBtc\":\"3.62500000\"") != std::string::npos);
    assert(enriched.find("\"unallocatedRewardBtc\":\"3.62500000\"") != std::string::npos);
    assert(enriched.find("\"decodedOutputs\":[") != std::string::npos);
    assert(enriched.find("\"witnessCommitment\"") != std::string::npos);

    // Verify "SL\xff" push-wrapper in scriptSigHead does NOT pollute poolGraffiti
    // and allows templateGraffiti fallback to shine through untouched.
    {
        uint8_t sl_head[7] = {0x03, 0x00, 0xd1, 0x0c, 0x53, 0x4c, 0xff};
        job.setScriptSigHead(capnp::Data::Reader(sl_head, sizeof(sl_head)));

        kj::String j1 = transcoder.encodeMessage(root.asReader());
        std::string e1 = enricher.enrichMiningJobJson(job.asReader(), j1.cStr());
        assert(e1.find("\"poolGraffiti\"") == std::string::npos);

        const char* tpl_tag = "/MyLocalNode/";
        job.setTemplateGraffiti(capnp::Data::Reader(reinterpret_cast<const uint8_t*>(tpl_tag), strlen(tpl_tag)));
        kj::String j2 = transcoder.encodeMessage(root.asReader());
        std::string e2 = enricher.enrichMiningJobJson(job.asReader(), j2.cStr());
        assert(e2.find("\"poolGraffiti\":\"/MyLocalNode/\"") != std::string::npos);

        // Verify quotes and backslashes in poolGraffiti are JSON-escaped
        const char* special_tag = "/Pool\"A\\B/";
        job.setTemplateGraffiti(capnp::Data::Reader(reinterpret_cast<const uint8_t*>(special_tag), strlen(special_tag)));
        kj::String j3 = transcoder.encodeMessage(root.asReader());
        std::string e3 = enricher.enrichMiningJobJson(job.asReader(), j3.cStr());
        assert(e3.find("\"poolGraffiti\":\"/Pool\\\"A\\\\B/\"") != std::string::npos);
    }

    std::cout << "[PASS] test_enrich_mining_job" << std::endl;
}

void test_enrich_register_response() {
    MetaEnricher enricher(false, "bc");
    JsonTranscoder transcoder;

    capnp::MallocMessageBuilder builder;
    auto root = builder.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initRegisterResponse();
    resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
    resp.setServerAgent("sl-server/0.1.0");
    resp.setNetworkMagic(0xD9B4BEF9); // Mainnet

    kj::String base_json = transcoder.encodeMessage(root.asReader());
    std::string enriched = enricher.enrichRegisterResponseJson(resp.asReader(), base_json.cStr());

    assert(enriched.find("\"_meta\":{") != std::string::npos);
    assert(enriched.find("\"networkName\":\"mainnet\"") != std::string::npos);
    assert(enriched.find("\"networkMagicHex\":\"0xd9b4bef9\"") != std::string::npos);

    // Also test enrichMessage routing
    std::string enriched_msg = enricher.enrichMessage(root.asReader(), base_json.cStr());
    assert(enriched_msg == enriched);

    // Testnet5 (BIP 95 "FIVE")
    resp.setNetworkMagic(0x45564946);
    kj::String t5_json = transcoder.encodeMessage(root.asReader());
    std::string t5_enriched = enricher.enrichRegisterResponseJson(resp.asReader(), t5_json.cStr());
    assert(t5_enriched.find("\"networkName\":\"testnet5\"") != std::string::npos);
    assert(t5_enriched.find("\"networkMagicHex\":\"0x45564946\"") != std::string::npos);

    std::cout << "[PASS] test_enrich_register_response" << std::endl;
}

int main() {
    test_hash_inversion();
    test_helpers();
    test_parse_tx_out();
    test_enrich_mining_job();
    test_enrich_register_response();

    std::cout << "All test_meta_enricher assertions passed successfully!" << std::endl;
    return 0;
}
