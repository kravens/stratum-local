#pragma once

#include <string>
#include <vector>

namespace stratum_local {

struct ConfigEntry {
    std::string section; // normalized section name, or "" for root/CLI
    std::string key;     // normalized key (alphanumeric lowercase)
    std::string val;     // parsed value string
    int lineno{0};       // line in file or 0 for CLI
};

std::string trim(const std::string& s);
std::string normalize_key(const std::string& s);
bool parse_bool_val(const std::string& val, bool& out);
bool is_shared_file(const std::string& path);
bool section_matches(const std::string& current_sec, const std::vector<std::string>& allowed, bool is_dedicated);

std::string find_config_path(const std::string& preferred_name, const std::string& explicit_path, bool& is_explicit);
bool parse_ini_file(const std::string& file_path, std::vector<ConfigEntry>& out_entries, std::string& err_msg);
bool parse_cli_args(int argc, char* argv[], std::vector<ConfigEntry>& out_entries, std::string& conf_path, bool& conf_explicit, bool& help_requested);

} // namespace stratum_local
