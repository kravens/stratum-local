#pragma once

#include <string>
#include <string_view>
#include <vector>
#include <utility>
#include <cstddef>

namespace stratum_local {

/**
 * Trims leading and trailing ASCII whitespace from a string view.
 */
std::string_view trim_whitespace(std::string_view str);

/**
 * Escapes characters for JSON string output (quotes, backslashes, control chars).
 */
std::string escape_json(std::string_view str);

/**
 * Unescapes standard JSON escape sequences (\\", \\\\, \\n, \\r, \\t, etc.).
 */
std::string unescape_json(std::string_view str);

/**
 * Searches for a JSON key in `json` and extracts its value into `out_val`.
 * Handles string values (inside quotes), arrays, objects, and scalar primitives.
 * Returns the position after the value or std::string_view::npos if not found.
 */
size_t find_json_value(std::string_view json, std::string_view key, std::string_view& out_val);

/**
 * Splits a JSON array string `[ elem1, elem2, ... ]` into individual element slices.
 */
std::vector<std::string_view> split_json_array(std::string_view arr);

/**
 * Splits a JSON object string `{ "k1": v1, "k2": v2, ... }` into key-value slice pairs.
 */
std::vector<std::pair<std::string_view, std::string_view>> split_json_object(std::string_view obj);

} // namespace stratum_local
