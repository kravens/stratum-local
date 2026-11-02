#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <optional>
#include <span>

namespace stratum_local {

enum class Sv1Method {
    UNKNOWN = 0,
    SUBSCRIBE,
    AUTHORIZE,
    SUBMIT,
    SUGGEST_DIFFICULTY,
    SUGGEST_TARGET,
    CONFIGURE,
    EXTRANONCE_SUBSCRIBE,
    NOTIFY,
    SET_DIFFICULTY,
    SET_EXTRANONCE,
    SET_VERSION_MASK
};

struct Sv1Message {
    bool is_notification{false};
    bool is_response{false};
    std::string id_str;
    int64_t id{0};
    bool has_id{false};

    // If request / notification:
    Sv1Method method{Sv1Method::UNKNOWN};
    std::string method_str;
    std::vector<std::string> params;

    // If response:
    bool result_bool{false};
    bool has_result_bool{false};
    std::string result_raw;
    bool has_error{false};
    int error_code{0};
    std::string error_msg;
};

struct Sv1NotifyParams {
    std::string job_id;
    std::string prevhash_hex; // 8 BE 32-bit words as hex (64 chars)
    std::string coinb1_hex;
    std::string coinb2_hex;
    std::vector<std::string> merkle_branches_hex;
    std::string version_hex;
    std::string nbits_hex;
    std::string ntime_hex;
    bool clean_jobs{false};
};

struct Sv1SubscribeResult {
    std::vector<uint8_t> extranonce1;
    uint8_t extranonce2_size{4};
};

class Sv1Protocol {
public:
    static bool parse_line(std::string_view line, Sv1Message& out_msg);

    // Downstream Formatters (Mode A)
    static std::string format_subscribe_response(
        std::string_view id_str,
        std::span<const uint8_t> extranonce1,
        uint8_t extranonce2_size);

    static std::string format_authorize_response(
        std::string_view id_str,
        bool success);

    static std::string format_configure_response(
        std::string_view id_str,
        uint32_t version_mask = 0x1fffffe0);

    static std::string format_configure_request(
        uint64_t id,
        uint32_t version_mask);

    static std::string format_submit_response(
        std::string_view id_str,
        bool success,
        int error_code = 0,
        std::string_view error_msg = "");

    static std::string format_notify(
        const Sv1NotifyParams& notify);

    static std::string format_set_difficulty(
        double difficulty);

    static std::string format_suggest_difficulty(
        uint64_t id,
        double difficulty);

    static std::string format_set_extranonce(
        std::span<const uint8_t> extranonce1,
        uint8_t extranonce2_size);

    static std::string format_set_version_mask(
        uint32_t version_mask);

    // Upstream Formatters (Mode B)
    static std::string format_subscribe_request(
        uint64_t id,
        std::string_view user_agent);

    static std::string format_authorize_request(
        uint64_t id,
        std::string_view user,
        std::string_view pass);

    static std::string format_submit_request(
        uint64_t id,
        std::string_view user,
        std::string_view job_id,
        std::string_view extranonce2_hex,
        std::string_view ntime_hex,
        std::string_view nonce_hex,
        std::string_view version_bits_hex = "");

    // Upstream Response Parsers (Mode B)
    static bool parse_subscribe_response(
        const Sv1Message& msg,
        Sv1SubscribeResult& out_res);

    // Reads version-rolling.mask from a mining.configure request's parameter map.
    static bool parse_configure_mask(
        const Sv1Message& msg,
        uint32_t& out_mask);

    // Reads version-rolling.mask from a mining.configure response.
    static bool parse_configure_response(
        const Sv1Message& msg,
        uint32_t& out_mask);

    static bool parse_notify_params(
        const Sv1Message& msg,
        Sv1NotifyParams& out_notify);

    // Parses a positive finite difficulty from params[0] (numeric or quoted string)
    // of mining.suggest_difficulty or mining.set_difficulty.
    static bool parse_difficulty_param(
        const Sv1Message& msg,
        double& out_difficulty);
};

} // namespace stratum_local
