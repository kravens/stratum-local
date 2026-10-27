#include "stratum-local/json_codec.h"
#include <iostream>
#include <cassert>
#include <cstring>
#include <string>

using namespace stratum_local;

void test_hex_conversion() {
    uint8_t data[] = {0xab, 0x94, 0x84, 0x91, 0x07, 0x12, 0x65, 0xad};
    auto hex = to_hex_string(kj::arrayPtr(data, sizeof(data)));
    assert(hex == "ab948491071265ad");

    auto roundtrip = from_hex_string(kj::arrayPtr(hex.data(), hex.size()));
    assert(roundtrip.size() == sizeof(data));
    for (size_t i = 0; i < sizeof(data); ++i) {
        assert(roundtrip[i] == data[i]);
    }
    std::cout << "[PASS] test_hex_conversion" << std::endl;
}

void test_set_target_json_roundtrip() {
    JsonTranscoder transcoder;

    capnp::MallocMessageBuilder builder;
    auto root = builder.initRoot<stratum::capnp::StratumMessage>();
    auto set_target = root.initSetTarget();

    std::vector<uint8_t> target(32, 0x00);
    target[31] = 0x01; // target diff 1
    set_target.setTarget(capnp::Data::Reader(target.data(), static_cast<uint32_t>(target.size())));

    kj::String json = transcoder.encodeMessage(root.asReader());
    std::string s(json.cStr());
    assert(s.find("0000000000000000000000000000000000000000000000000000000000000001") != std::string::npos);
    assert(s.find("setTarget") != std::string::npos);

    capnp::MallocMessageBuilder decoded_builder;
    auto decoded_root = decoded_builder.initRoot<stratum::capnp::StratumMessage>();
    transcoder.decodeMessage(json.asPtr(), decoded_root);

    assert(decoded_root.isSetTarget());
    auto decoded_target = decoded_root.getSetTarget().getTarget();
    assert(decoded_target.size() == 32);
    assert(decoded_target[31] == 0x01);
    assert(decoded_target[0] == 0x00);

    std::cout << "[PASS] test_set_target_json_roundtrip" << std::endl;
}

void test_share_response_json_roundtrip() {
    JsonTranscoder transcoder;

    capnp::MallocMessageBuilder builder;
    auto root = builder.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initShareResponse();
    resp.setShareId(84);
    resp.setJobId(101);
    resp.setStatus(stratum::capnp::ShareStatus::ACCEPTED);
    resp.setReason("");
    resp.setBlockFound(false);

    kj::String json = transcoder.encodeMessage(root.asReader());
    std::string s(json.cStr());
    assert(s.find("\"shareId\":84") != std::string::npos);
    assert(s.find("\"jobId\":101") != std::string::npos);
    assert(s.find("\"status\":\"accepted\"") != std::string::npos);
    assert(s.find("\"reason\":\"\"") != std::string::npos);
    assert(s.find("\"blockFound\":false") != std::string::npos);

    capnp::MallocMessageBuilder decoded_builder;
    auto decoded_root = decoded_builder.initRoot<stratum::capnp::StratumMessage>();
    transcoder.decodeMessage(json.asPtr(), decoded_root);

    assert(decoded_root.isShareResponse());
    assert(decoded_root.getShareResponse().getShareId() == 84);
    assert(decoded_root.getShareResponse().getJobId() == 101);
    assert(decoded_root.getShareResponse().getStatus() == stratum::capnp::ShareStatus::ACCEPTED);
    assert(decoded_root.getShareResponse().getBlockFound() == false);
    assert(decoded_root.getShareResponse().getReason().size() == 0);

    std::cout << "[PASS] test_share_response_json_roundtrip" << std::endl;
}

void test_submit_share_json_decode() {
    JsonTranscoder transcoder;

    // Simulate JSON sent by a client over /ws/json
    const char* client_json = R"({
        "submitShare": {
            "shareId": 42,
            "jobId": "101",
            "nonce": 305419896,
            "ntime": 1700000005,
            "version": 536870912,
            "minerExtranonce": "01020304",
            "minerGraffiti": "01020304"
        }
    })";

    capnp::MallocMessageBuilder builder;
    auto root = builder.initRoot<stratum::capnp::StratumMessage>();
    transcoder.decodeMessage(kj::arrayPtr(client_json, strlen(client_json)), root);

    assert(root.isSubmitShare());
    auto share = root.getSubmitShare();
    assert(share.getShareId() == 42);
    assert(share.getJobId() == 101);
    assert(share.getNonce() == 305419896);
    assert(share.getNtime() == 1700000005);
    assert(share.getVersion() == 536870912);
    auto en = share.getMinerExtranonce();
    assert(en.size() == 4);
    assert(en[0] == 0x01 && en[1] == 0x02 && en[2] == 0x03 && en[3] == 0x04);
    auto graf = share.getMinerGraffiti();
    assert(graf.size() == 4);
    assert(graf[0] == 0x01 && graf[1] == 0x02 && graf[2] == 0x03 && graf[3] == 0x04);

    std::cout << "[PASS] test_submit_share_json_decode" << std::endl;
}

int main() {
    test_hex_conversion();
    test_set_target_json_roundtrip();
    test_share_response_json_roundtrip();
    test_submit_share_json_decode();

    std::cout << "All test_json_codec assertions passed successfully!" << std::endl;
    return 0;
}
