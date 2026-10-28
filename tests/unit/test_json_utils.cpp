#include "stratum-local/json_utils.h"

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

using namespace stratum_local;

static void test_trim_whitespace() {
    assert(trim_whitespace("") == "");
    assert(trim_whitespace("   ") == "");
    assert(trim_whitespace("\t\r\n ") == "");
    assert(trim_whitespace("  hello  ") == "hello");
    assert(trim_whitespace("foo bar") == "foo bar");
    assert(trim_whitespace(" \n\r\t abc \t ") == "abc");
    std::cout << "[PASS] test_trim_whitespace" << std::endl;
}

static void test_escape_unescape_json() {
    std::string orig = "hello \"world\" \\ / \b \f \n \r \t";
    std::string esc = escape_json(orig);
    assert(esc.find("\\\"world\\\"") != std::string::npos);
    assert(esc.find("\\\\") != std::string::npos);
    assert(esc.find("\\n") != std::string::npos);
    assert(esc.find("\\r") != std::string::npos);
    assert(esc.find("\\t") != std::string::npos);

    std::string unesc = unescape_json(esc);
    assert(unesc == orig);

    // No escapes
    assert(unescape_json("simple_string") == "simple_string");
    std::cout << "[PASS] test_escape_unescape_json" << std::endl;
}

static void test_find_json_value() {
    std::string_view json = R"({
        "method": "mining.subscribe",
        "id": 1,
        "is_valid": true,
        "ratio": 1.25,
        "params": ["agent/1.0", "ext1"],
        "extra": {"nested": "value", "count": 10}
    })";

    std::string_view val;
    assert(find_json_value(json, "method", val) != std::string_view::npos);
    assert(val == "mining.subscribe");

    assert(find_json_value(json, "id", val) != std::string_view::npos);
    assert(val == "1");

    assert(find_json_value(json, "is_valid", val) != std::string_view::npos);
    assert(val == "true");

    assert(find_json_value(json, "ratio", val) != std::string_view::npos);
    assert(val == "1.25");

    assert(find_json_value(json, "params", val) != std::string_view::npos);
    assert(val == "[\"agent/1.0\", \"ext1\"]");

    assert(find_json_value(json, "extra", val) != std::string_view::npos);
    assert(val == "{\"nested\": \"value\", \"count\": 10}");

    assert(find_json_value(json, "nonexistent", val) == std::string_view::npos);
    std::cout << "[PASS] test_find_json_value" << std::endl;
}

static void test_split_json_array() {
    auto empty_arr = split_json_array("[]");
    assert(empty_arr.empty());

    auto nums = split_json_array("[1, 2, 3]");
    assert(nums.size() == 3);
    assert(nums[0] == "1");
    assert(nums[1] == "2");
    assert(nums[2] == "3");

    auto strings = split_json_array("[\"first\", \"second\", \"third\"]");
    assert(strings.size() == 3);
    assert(strings[0] == "first");
    assert(strings[1] == "second");
    assert(strings[2] == "third");

    auto mixed = split_json_array("[\"miner\", [1, 2], {\"a\": \"b\"}, 42]");
    assert(mixed.size() == 4);
    assert(mixed[0] == "miner");
    assert(mixed[1] == "[1, 2]");
    assert(mixed[2] == "{\"a\": \"b\"}");
    assert(mixed[3] == "42");

    std::cout << "[PASS] test_split_json_array" << std::endl;
}

static void test_split_json_object() {
    auto empty_obj = split_json_object("{}");
    assert(empty_obj.empty());

    std::string_view obj_str = R"({"name": "alice", "score": 99.5, "tags": ["a", "b"], "meta": {"k": 1}})";
    auto entries = split_json_object(obj_str);
    assert(entries.size() == 4);
    assert(entries[0].first == "name");
    assert(entries[0].second == "alice");
    assert(entries[1].first == "score");
    assert(entries[1].second == "99.5");
    assert(entries[2].first == "tags");
    assert(entries[2].second == "[\"a\", \"b\"]");
    assert(entries[3].first == "meta");
    assert(entries[3].second == "{\"k\": 1}");

    std::cout << "[PASS] test_split_json_object" << std::endl;
}

int main() {
    test_trim_whitespace();
    test_escape_unescape_json();
    test_find_json_value();
    test_split_json_array();
    test_split_json_object();
    std::cout << "All JSON utility unit tests passed!" << std::endl;
    return 0;
}
