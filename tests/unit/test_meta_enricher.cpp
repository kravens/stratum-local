#include "stratum-local/proto/meta_enricher.h"
#include "stratum-local/proto/json_codec.h"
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

    // 1. Witness commitment output from Test Vector 3:
    // Value: 0 sats (8 bytes 00)
    // ScriptLen: 0x26 = 38 bytes
    // Script: 6a 24 aa 21 a9 ed <32 bytes zeros>
    const char* txout_hex = "0000000000000000266a24aa21a9ed0000000000000000000000000000000000000000000000000000000000000000";
    std::vector<uint8_t> txout = from_hex_string(
        kj::arrayPtr(txout_hex, strlen(txout_hex))
    );

    auto decoded = enricher.parseTxOut(txout.data(), txout.size());
    assert(decoded.type == "witnessCommitment");
    assert(decoded.value_sats == 0);
    assert(decoded.value_btc == "0.00000000");
    assert(decoded.commitment == "aa21a9ed00000000000000000000000000000000000000000000000000000000");

    std::cout << "[PASS] test_parse_tx_out" << std::endl;
}

void test_enrich_mining_job() {
    MetaEnricher enricher(false, "bc");
    JsonTranscoder transcoder;

    capnp::MallocMessageBuilder builder;
    auto root = builder.initRoot<stratum::capnp::StratumMessage>();
    auto job = root.initMiningJob();
    job.setJobId(101);
    job.setVersionRollingMask(0x1fffe000);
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
    job.setFeesSats(50000000); // 0.5 BTC
    job.setTotalRewardSats(362500000); // 3.625 BTC (3.125 subsidy + 0.5 fees)
    job.setUnallocatedRewardSats(362500000);

    auto req = job.initRequiredOutputs(1);
    const char* txout_hex = "0000000000000000266a24aa21a9ed0000000000000000000000000000000000000000000000000000000000000000";
    std::vector<uint8_t> txout = from_hex_string(
        kj::arrayPtr(txout_hex, strlen(txout_hex))
    );
    req.set(0, capnp::Data::Reader(txout.data(), static_cast<uint32_t>(txout.size())));

    kj::String base_json = transcoder.encodeMessage(root.asReader());
    std::string enriched = enricher.enrichMiningJobJson(job.asReader(), base_json.cStr());

    assert(enriched.find("\"_meta\":{") != std::string::npos);
    assert(enriched.find("\"blockHash\":\"0000000000000000000172014ba58d66455762add0512355ad651207918494ab\"") != std::string::npos);
    assert(enriched.find("\"versionHex\":\"0x20000000\"") != std::string::npos);
    assert(enriched.find("\"versionRollingMaskHex\":\"0x1fffe000\"") != std::string::npos);
    assert(enriched.find("\"ntimeIso\":\"2023-11-14T22:13:20Z\"") != std::string::npos);
    assert(enriched.find("\"minNtimeIso\":\"2023-11-14T22:13:20Z\"") != std::string::npos);
    assert(enriched.find("\"totalRewardBtc\":\"3.62500000\"") != std::string::npos);
    assert(enriched.find("\"subsidyBtc\":\"3.12500000\"") != std::string::npos);
    assert(enriched.find("\"feesBtc\":\"0.50000000\"") != std::string::npos);
    assert(enriched.find("\"unallocatedRewardBtc\":\"3.62500000\"") != std::string::npos);
    assert(enriched.find("\"decodedOutputs\":[") != std::string::npos);
    assert(enriched.find("\"witnessCommitment\"") != std::string::npos);

    std::cout << "[PASS] test_enrich_mining_job" << std::endl;
}

void test_enrich_register_response() {
    MetaEnricher enricher(false, "bc");
    JsonTranscoder transcoder;

    capnp::MallocMessageBuilder builder;
    auto root = builder.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initRegisterResponse();
    resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
    resp.setServerAgent("stratum-locald/0.1.0");
    resp.setSessionId(42);
    resp.setNetworkMagic(0xD9B4BEF9); // Mainnet

    std::array<uint8_t, 32> target = {0};
    target[31] = 0x00;
    target[30] = 0x01; // Diff 256.0
    resp.setInitialTarget(capnp::Data::Reader(target.data(), target.size()));

    kj::String base_json = transcoder.encodeMessage(root.asReader());
    std::string enriched = enricher.enrichRegisterResponseJson(resp.asReader(), base_json.cStr());

    assert(enriched.find("\"_meta\":{") != std::string::npos);
    assert(enriched.find("\"networkName\":\"mainnet\"") != std::string::npos);
    assert(enriched.find("\"networkMagicHex\":\"0xd9b4bef9\"") != std::string::npos);
    assert(enriched.find("\"difficulty\":") != std::string::npos);

    // Also test enrichMessage routing
    std::string enriched_msg = enricher.enrichMessage(root.asReader(), base_json.cStr());
    assert(enriched_msg == enriched);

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
