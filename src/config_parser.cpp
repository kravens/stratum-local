#include "stratum-local/config_parser.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iostream>

namespace stratum_local {

std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::string normalize_key(const std::string& s) {
    std::string out;
    size_t start = 0;
    while (start < s.size() && s[start] == '-') {
        start++;
    }
    for (size_t i = start; i < s.size(); ++i) {
        char c = s[i];
        if (c == '_' || c == '-' || std::isspace(static_cast<unsigned char>(c))) continue;
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool parse_bool_val(const std::string& val, bool& out) {
    std::string v = trim(val);
    for (auto& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v == "1" || v == "true" || v == "yes" || v == "t" || v == "y" || v == "on") {
        out = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "f" || v == "n" || v == "off") {
        out = false;
        return true;
    }
    return false;
}

bool is_shared_file(const std::string& path) {
    return path.find("stratum-local.conf") != std::string::npos;
}

bool section_matches(const std::string& current_sec, const std::vector<std::string>& allowed, bool is_dedicated) {
    if (current_sec.empty()) return true;
    if (current_sec == "common") return true;
    for (const auto& a : allowed) {
        if (current_sec == a) return true;
    }
    if (is_dedicated && current_sec == "server") {
        return true;
    }
    return false;
}

std::string find_config_path(const std::string& preferred_name, const std::string& explicit_path, bool& is_explicit) {
    if (!explicit_path.empty()) {
        is_explicit = true;
        return explicit_path;
    }
    is_explicit = false;

    std::vector<std::string> candidates = { preferred_name };
    const char* home = std::getenv("HOME");
    if (home) {
        candidates.push_back(std::string(home) + "/.stratum-local/" + preferred_name);
    }
    candidates.push_back("/etc/stratum-local/" + preferred_name);
    candidates.push_back("/etc/" + preferred_name);

    if (preferred_name != "stratum-local.conf") {
        candidates.push_back("stratum-local.conf");
        if (home) {
            candidates.push_back(std::string(home) + "/.stratum-local/stratum-local.conf");
        }
        candidates.push_back("/etc/stratum-local/stratum-local.conf");
        candidates.push_back("/etc/stratum-local.conf");
    }

    for (const auto& c : candidates) {
        std::ifstream test(c);
        if (test.good()) return c;
    }
    return "";
}

bool parse_ini_file(const std::string& file_path, std::vector<ConfigEntry>& out_entries, std::string& err_msg) {
    std::ifstream file(file_path);
    if (!file.is_open()) {
        err_msg = "unable to open config file: " + file_path;
        return false;
    }

    std::string line;
    std::string current_section;
    int lineno = 0;

    while (std::getline(file, line)) {
        lineno++;
        std::string t = trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;

        if (t.front() == '[' && t.back() == ']') {
            std::string norm_sec;
            for (char c : t.substr(1, t.size() - 2)) {
                if (c != '-' && c != '_' && !std::isspace(static_cast<unsigned char>(c))) {
                    norm_sec.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                }
            }
            current_section = norm_sec;
            continue;
        }

        while (!t.empty() && t[0] == '-') {
            t = t.substr(1);
        }
        t = trim(t);
        if (t.empty()) continue;

        size_t eq_pos = t.find('=');
        std::string raw_key, raw_val;
        if (eq_pos != std::string::npos) {
            raw_key = trim(t.substr(0, eq_pos));
            raw_val = trim(t.substr(eq_pos + 1));
        } else {
            std::string lk = t;
            for (auto& c : lk) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lk.rfind("no-", 0) == 0 || lk.rfind("no_", 0) == 0) {
                raw_key = t.substr(3);
                raw_val = "0";
            } else if (lk.rfind("no", 0) == 0 && lk.size() > 2) {
                raw_key = t.substr(2);
                raw_val = "0";
            } else {
                raw_key = t;
                raw_val = "1";
            }
        }

        if (raw_val.size() >= 2 && ((raw_val.front() == '"' && raw_val.back() == '"') || (raw_val.front() == '\'' && raw_val.back() == '\''))) {
            raw_val = raw_val.substr(1, raw_val.size() - 2);
        }

        out_entries.push_back({current_section, normalize_key(raw_key), raw_val, lineno});
    }
    return true;
}

bool parse_cli_args(int argc, char* argv[], std::vector<ConfigEntry>& out_entries, std::string& conf_path, bool& conf_explicit, bool& help_requested) {
    help_requested = false;
    conf_explicit = false;
    conf_path.clear();

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help" || arg == "-help") {
            help_requested = true;
            continue;
        }
        if ((arg == "-c" || arg == "-conf" || arg == "--conf" || arg == "-config" || arg == "--config") && i + 1 < argc) {
            conf_path = argv[++i];
            conf_explicit = true;
            continue;
        }
        if (arg.rfind("--conf=", 0) == 0 || arg.rfind("-conf=", 0) == 0 ||
            arg.rfind("--config=", 0) == 0 || arg.rfind("-config=", 0) == 0 ||
            arg.rfind("-c=", 0) == 0) {
            size_t eq = arg.find('=');
            conf_path = arg.substr(eq + 1);
            conf_explicit = true;
            continue;
        }
        if (arg.empty() || arg[0] != '-') continue;

        size_t dash_count = 0;
        while (dash_count < arg.size() && arg[dash_count] == '-') {
            dash_count++;
        }
        std::string s = arg.substr(dash_count);
        size_t eq = s.find('=');
        std::string key, val;
        if (eq != std::string::npos) {
            key = s.substr(0, eq);
            val = s.substr(eq + 1);
        } else if (i + 1 < argc && (argv[i + 1][0] != '-' || (argv[i + 1][1] >= '0' && argv[i + 1][1] <= '9'))) {
            key = s;
            val = argv[++i];
        } else {
            std::string lk = s;
            for (auto& c : lk) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lk.rfind("no-", 0) == 0 || lk.rfind("no_", 0) == 0) {
                key = s.substr(3);
                val = "0";
            } else if (lk.rfind("no", 0) == 0 && lk.size() > 2) {
                key = s.substr(2);
                val = "0";
            } else {
                key = s;
                val = "1";
            }
        }

        out_entries.push_back({"", normalize_key(key), val, 0});
    }
    return true;
}

} // namespace stratum_local
