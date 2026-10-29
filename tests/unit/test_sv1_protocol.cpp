#include "stratum-local/sv1/sv1_protocol.h"
#include "stratum-local/common.h"
#include <cassert>
#include <cmath>
#include <iostream>

using namespace stratum_local;

static void test_subscribe_request() {
    std::string line = "{\"id\": 1, \"method\": \"mining.subscribe\", \"params\": [\"cgminer/4.10.0\"]}\n";
    Sv1Message msg;
    bool ok = Sv1Protocol::parse_line(line, msg);
    assert(ok);
    assert(msg.method == Sv1Method::SUBSCRIBE);
    assert(msg.has_id);
    assert(msg.id == 1);
    assert(msg.params.size() == 1);
    assert(msg.params[0] == "cgminer/4.10.0");
}

static void test_authorize_request() {
    std::string line = "{\"id\": 2, \"method\": \"mining.authorize\", \"params\": [\"axe01\", \"x\"]}\n";
    Sv1Message msg;
    bool ok = Sv1Protocol::parse_line(line, msg);
    assert(ok);
    assert(msg.method == Sv1Method::AUTHORIZE);
    assert(msg.has_id);
    assert(msg.id == 2);
    assert(msg.params.size() == 2);
    assert(msg.params[0] == "axe01");
    assert(msg.params[1] == "x");
}

static void test_submit_request() {
    std::string line = "{\"id\": 4, \"method\": \"mining.submit\", \"params\": [\"axe01\", \"1a\", \"00000001\", \"64a1b2c3\", \"12345678\", \"20000000\"]}\n";
    Sv1Message msg;
    bool ok = Sv1Protocol::parse_line(line, msg);
    assert(ok);
    assert(msg.method == Sv1Method::SUBMIT);
    assert(msg.has_id);
    assert(msg.id == 4);
    assert(msg.params.size() == 6);
    assert(msg.params[0] == "axe01");
    assert(msg.params[1] == "1a");
    assert(msg.params[2] == "00000001");
    assert(msg.params[3] == "64a1b2c3");
    assert(msg.params[4] == "12345678");
    assert(msg.params[5] == "20000000");
}

static void test_subscribe_response_parsing() {
    // Upstream pool response to subscribe (legacy 2-tuple with set_difficulty)
    std::string line = "{\"id\":1,\"result\":[[[\"mining.set_difficulty\",\"01\"],[\"mining.notify\",\"01\"]],\"01020304\",4],\"error\":null}\n";
    Sv1Message msg;
    bool ok = Sv1Protocol::parse_line(line, msg);
    assert(ok);
    assert(msg.is_response);
    assert(!msg.has_error);

    Sv1SubscribeResult res;
    ok = Sv1Protocol::parse_subscribe_response(msg, res);
    assert(ok);
    assert(res.extranonce2_size == 4);
    std::vector<uint8_t> expected_extranonce1 = {0x01, 0x02, 0x03, 0x04};
    assert(res.extranonce1 == expected_extranonce1);

    // Downstream gateway response (ckpool style: notify only, no mining.set_difficulty)
    std::vector<uint8_t> en1 = {0x02, 0x00};
    std::string formatted = Sv1Protocol::format_subscribe_response("2", en1, 4);
    assert(formatted.find("mining.set_difficulty") == std::string::npos);
    assert(formatted.find("mining.notify") != std::string::npos);
    assert(formatted.find("\"0200\"") != std::string::npos);

    Sv1Message ds_msg;
    assert(Sv1Protocol::parse_line(formatted, ds_msg));
    assert(ds_msg.is_response);
    assert(!ds_msg.has_error);
    Sv1SubscribeResult ds_res;
    assert(Sv1Protocol::parse_subscribe_response(ds_msg, ds_res));
    assert(ds_res.extranonce1 == en1);
    assert(ds_res.extranonce2_size == 4);
}

static void test_notify_parsing() {
    std::string line = "{\"id\":null,\"method\":\"mining.notify\",\"params\":[\"42\",\"00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\",\"0100000001000000\",\"00000000\",[\"1111111111111111111111111111111111111111111111111111111111111111\",\"2222222222222222222222222222222222222222222222222222222222222222\"],\"20000000\",\"1d00ffff\",\"65000000\",true]}\n";
    Sv1Message msg;
    bool ok = Sv1Protocol::parse_line(line, msg);
    assert(ok);
    assert(msg.method == Sv1Method::NOTIFY);
    assert(msg.is_notification);

    Sv1NotifyParams notify;
    ok = Sv1Protocol::parse_notify_params(msg, notify);
    assert(ok);
    assert(notify.job_id == "42");
    assert(notify.prevhash_hex == "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff");
    assert(notify.coinb1_hex == "0100000001000000");
    assert(notify.coinb2_hex == "00000000");
    assert(notify.merkle_branches_hex.size() == 2);
    assert(notify.merkle_branches_hex[0] == "1111111111111111111111111111111111111111111111111111111111111111");
    assert(notify.merkle_branches_hex[1] == "2222222222222222222222222222222222222222222222222222222222222222");
    assert(notify.version_hex == "20000000");
    assert(notify.nbits_hex == "1d00ffff");
    assert(notify.ntime_hex == "65000000");
    assert(notify.clean_jobs == true);
}

static void test_submit_response_formatting() {
    std::string succ = Sv1Protocol::format_submit_response("4", true);
    assert(succ.find("\"result\":true") != std::string::npos);

    std::string fail = Sv1Protocol::format_submit_response("4", false, 21, "Job not found");
    assert(fail.find("\"result\":false") != std::string::npos);
    assert(fail.find("21") != std::string::npos);
    assert(fail.find("Job not found") != std::string::npos);
}

static void test_configure_response_formatting() {
    std::string resp = Sv1Protocol::format_configure_response("1");
    assert(resp.find("\"version-rolling\":true") != std::string::npos);
    assert(resp.find("\"version-rolling.mask\":\"1fffffe0\"") != std::string::npos);

    std::string custom = Sv1Protocol::format_configure_response("2", 0x1fffe000);
    assert(custom.find("\"version-rolling.mask\":\"1fffe000\"") != std::string::npos);
}

static void test_configure_negotiation_parsing() {
    std::string req = Sv1Protocol::format_configure_request(3, 0x1fffffe0);
    assert(req.find("\"method\":\"mining.configure\"") != std::string::npos);
    assert(req.find("\"version-rolling.mask\":\"1fffffe0\"") != std::string::npos);

    Sv1Message req_msg;
    assert(Sv1Protocol::parse_line(req, req_msg));
    uint32_t client_mask = 0;
    assert(Sv1Protocol::parse_configure_mask(req_msg, client_mask));
    assert(client_mask == 0x1fffffe0);

    Sv1Message client_msg;
    assert(Sv1Protocol::parse_line(
        R"({"id": 1, "method": "mining.configure", "params": [["version-rolling"], {"version-rolling.mask": "18000000"}]})",
        client_msg));
    uint32_t parsed_client = 0;
    assert(Sv1Protocol::parse_configure_mask(client_msg, parsed_client));
    assert(parsed_client == 0x18000000);

    Sv1Message no_mask_msg;
    assert(Sv1Protocol::parse_line(
        R"({"id": 1, "method": "mining.configure", "params": [["version-rolling"], {}]})",
        no_mask_msg));
    uint32_t unused = 0;
    assert(!Sv1Protocol::parse_configure_mask(no_mask_msg, unused));

    Sv1Message resp_msg;
    assert(Sv1Protocol::parse_line(
        R"({"id": 3, "result": {"version-rolling": true, "version-rolling.mask": "1fffe000"}, "error": null})",
        resp_msg));
    uint32_t server_mask = 0;
    assert(Sv1Protocol::parse_configure_response(resp_msg, server_mask));
    assert(server_mask == 0x1fffe000);

    Sv1Message unsupported_msg;
    assert(Sv1Protocol::parse_line(
        R"({"id": 3, "result": {"version-rolling": false}, "error": null})",
        unsupported_msg));
    assert(!Sv1Protocol::parse_configure_response(unsupported_msg, unused));

    std::string set_mask = Sv1Protocol::format_set_version_mask(0x1fffe000);
    assert(set_mask.find("\"method\":\"mining.set_version_mask\"") != std::string::npos);
    assert(set_mask.find("[\"1fffe000\"]") != std::string::npos);

    Sv1Message set_mask_msg;
    assert(Sv1Protocol::parse_line(set_mask, set_mask_msg));
    assert(set_mask_msg.method == Sv1Method::SET_VERSION_MASK);
}

static void test_suggest_difficulty_parsing() {
    Sv1Message req_msg;
    assert(Sv1Protocol::parse_line(
        R"({"id": 5, "method": "mining.suggest_difficulty", "params": [1024]})",
        req_msg));
    assert(req_msg.method == Sv1Method::SUGGEST_DIFFICULTY);
    assert(req_msg.has_id && !req_msg.is_notification);
    double diff = 0.0;
    assert(Sv1Protocol::parse_difficulty_param(req_msg, diff));
    assert(std::abs(diff - 1024.0) < 1e-12);

    Sv1Message str_msg;
    assert(Sv1Protocol::parse_line(
        R"({"id": null, "method": "mining.suggest_difficulty", "params": ["512.5"]})",
        str_msg));
    assert(str_msg.method == Sv1Method::SUGGEST_DIFFICULTY);
    assert(str_msg.is_notification);
    assert(Sv1Protocol::parse_difficulty_param(str_msg, diff));
    assert(std::abs(diff - 512.5) < 1e-12);

    Sv1Message sci_msg;
    assert(Sv1Protocol::parse_line(
        R"({"method": "mining.suggest_difficulty", "params": [1e-05]})",
        sci_msg));
    assert(sci_msg.is_notification);
    assert(Sv1Protocol::parse_difficulty_param(sci_msg, diff));
    assert(std::abs(diff - 1e-5) < 1e-15);

    for (const char* bad_line : {
             R"({"id": 5, "method": "mining.suggest_difficulty", "params": []})",
             R"({"id": 5, "method": "mining.suggest_difficulty", "params": [0]})",
             R"({"id": 5, "method": "mining.suggest_difficulty", "params": [-16]})",
             R"({"id": 5, "method": "mining.suggest_difficulty", "params": ["nan"]})",
             R"({"id": 5, "method": "mining.suggest_difficulty", "params": ["inf"]})",
             R"({"id": 5, "method": "mining.suggest_difficulty", "params": ["0x100"]})",
             R"({"id": 5, "method": "mining.suggest_difficulty", "params": ["100abc"]})"}) {
        Sv1Message bad_msg;
        assert(Sv1Protocol::parse_line(bad_line, bad_msg));
        assert(!Sv1Protocol::parse_difficulty_param(bad_msg, diff));
    }
}

int main() {
    std::cout << "Running Sv1Protocol unit tests..." << std::endl;
    test_subscribe_request();
    test_authorize_request();
    test_submit_request();
    test_subscribe_response_parsing();
    test_notify_parsing();
    test_submit_response_formatting();
    test_configure_response_formatting();
    test_configure_negotiation_parsing();
    test_suggest_difficulty_parsing();
    std::cout << "All Sv1Protocol unit tests passed!" << std::endl;
    return 0;
}
