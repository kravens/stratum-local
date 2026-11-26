#include "stratum-local/tag/stratum_tag.h"
#include "stratum-local/common.h"
#include "stratum-local/config.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace stratum_local;

void test_op_return_script_and_txout() {
    std::cout << "[RUN] test_op_return_script_and_txout..." << std::endl;
    std::vector<uint8_t> script;
    std::vector<uint8_t> txout;
    std::string err;

    // 1. Empty payload -> bare OP_RETURN (0x6a)
    assert(build_op_return_script({}, false, script, err));
    assert(script.size() == 1 && script[0] == 0x6a);
    assert(build_op_return_txout({}, false, txout, err));
    assert(txout.size() == 10); // 8B value(0) + 1B len(1) + 1B 0x6a
    uint64_t total_sats = 999;
    std::string reason, detail;
    assert(validate_miner_vouts(txout, 1, 0, false, false, total_sats, reason, detail));
    assert(total_sats == 0);

    // 2. Short payload (<= 75 bytes): direct push opcode
    std::string msg = "Hello Stratum Local";
    std::vector<uint8_t> msg_bytes(msg.begin(), msg.end());
    assert(build_op_return_script(msg_bytes, false, script, err));
    assert(script.size() == 2 + msg_bytes.size());
    assert(script[0] == 0x6a);
    assert(script[1] == msg_bytes.size());
    assert(build_op_return_txout(msg_bytes, false, txout, err));
    assert(txout.size() == 8 + 1 + script.size());
    assert(validate_miner_vouts(txout, 1, 0, false, false, total_sats, reason, detail));
    assert(total_sats == 0);

    // 3. 80-byte payload (max standard): uses OP_PUSHDATA1 (0x4c), total script = 83 bytes
    std::vector<uint8_t> max_std(80, 0xAB);
    assert(build_op_return_script(max_std, false, script, err));
    assert(script.size() == 83);
    assert(script[0] == 0x6a && script[1] == 0x4c && script[2] == 80);
    assert(build_op_return_txout(max_std, false, txout, err));
    assert(validate_miner_vouts(txout, 1, 0, false, false, total_sats, reason, detail));

    // 4. 81-byte payload: rejected in standard mode, allowed in non-standard mode
    std::vector<uint8_t> over_std(81, 0xCD);
    assert(!build_op_return_script(over_std, false, script, err));
    assert(build_op_return_script(over_std, true, script, err));
    assert(script.size() == 84);
    assert(build_op_return_txout(over_std, true, txout, err));
    assert(!validate_miner_vouts(txout, 1, 0, false, false, total_sats, reason, detail));
    assert(validate_miner_vouts(txout, 1, 0, false, true, total_sats, reason, detail));

    std::cout << "[PASS] test_op_return_script_and_txout" << std::endl;
}

void test_parse_tag_file_content() {
    std::cout << "[RUN] test_parse_tag_file_content..." << std::endl;

    std::vector<std::vector<uint8_t>> payloads;
    std::string err;
    const std::string content =
        "# comment line\n"
        "\n"
        "  Mined at home  \n"
        "hex:52534b424c4f434b3a01020304\r\n"
        "HEX:0xdeadbeef\n"
        "   # another comment\n";

    assert(parse_tag_file_content(content, payloads, err));
    assert(payloads.size() == 3);
    assert(std::string(payloads[0].begin(), payloads[0].end()) == "Mined at home");
    assert(payloads[1].size() == 13);
    assert(payloads[1][0] == 'R' && payloads[1][9] == 0x01 && payloads[1][12] == 0x04);
    assert(payloads[2] == (std::vector<uint8_t>{0xde, 0xad, 0xbe, 0xef}));

    // Malformed hex line fails cleanly
    assert(!parse_tag_file_content("hex:123\n", payloads, err));
    assert(!err.empty());
    assert(!parse_tag_file_content("hex:zzzz\n", payloads, err));
    assert(!err.empty());

    std::cout << "[PASS] test_parse_tag_file_content" << std::endl;
}

void test_load_tag_config() {
    std::cout << "[RUN] test_load_tag_config..." << std::endl;

    const std::string conf_path = "/tmp/test_sl_tag_unit.conf";
    {
        std::ofstream out(conf_path);
        out << "[common]\n"
            << "min_diff=2.0\n"
            << "timeout=90\n"
            << "[tag]\n"
            << "upstream=tcp://127.0.0.1:3332\n"
            << "listen=tcp://127.0.0.1:3334\n"
            << "text=FromINI\n"
            << "hex=0x01020304\n"
            << "poll_interval_ms=250\n";
    }

    // 1. Load from INI
    {
        TagConfig cfg;
        std::string err;
        std::string arg0 = "sl-tag";
        std::string arg1 = "-c";
        std::string arg2 = conf_path;
        char* argv[] = {arg0.data(), arg1.data(), arg2.data()};
        assert(load_tag_config(3, argv, cfg, err));
        assert(cfg.listen_endpoint.port == 3334);
        assert(cfg.upstream_endpoint.port == 3332);
        assert(cfg.vardiff.min_difficulty == 2.0);
        assert(cfg.inactivity_timeout_seconds == 90);
        assert(cfg.poll_interval_ms == 250);
        assert(cfg.payloads.size() == 2);
        assert(std::string(cfg.payloads[0].begin(), cfg.payloads[0].end()) == "FromINI");
        assert(cfg.payloads[1] == (std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04}));
    }

    // 2. CLI --text overrides INI payloads
    {
        TagConfig cfg;
        std::string err;
        std::string arg0 = "sl-tag";
        std::string arg1 = "-c";
        std::string arg2 = conf_path;
        std::string arg3 = "--text";
        std::string arg4 = "OverrideTag";
        char* argv[] = {arg0.data(), arg1.data(), arg2.data(), arg3.data(), arg4.data()};
        assert(load_tag_config(5, argv, cfg, err));
        assert(cfg.payloads.size() == 1);
        assert(std::string(cfg.payloads[0].begin(), cfg.payloads[0].end()) == "OverrideTag");
    }

    std::remove(conf_path.c_str());
    std::cout << "[PASS] test_load_tag_config" << std::endl;
}

int main() {
    test_op_return_script_and_txout();
    test_parse_tag_file_content();
    test_load_tag_config();
    std::cout << "ALL TAG UNIT TESTS PASSED!" << std::endl;
    return 0;
}
