#include "stratum-local/service_config.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>

namespace stratum_local {

namespace {

std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::string normalize_key(const std::string& s) {
    std::string out;
    size_t start = 0;
    while (start < s.size() && (s[start] == '-' || std::isspace(static_cast<unsigned char>(s[start])))) {
        start++;
    }
    for (size_t i = start; i < s.size(); ++i) {
        char c = s[i];
        if (std::isspace(static_cast<unsigned char>(c)) || c == '_' || c == '-') continue;
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool parse_bool_val(const std::string& val, bool& out) {
    std::string v = trim(val);
    for (auto& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v == "1" || v == "true" || v == "yes" || v == "t" || v == "y") {
        out = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "f" || v == "n") {
        out = false;
        return true;
    }
    return false;
}

bool extract_cli_conf(int argc, char* argv[], std::string& out_path, bool& help_requested) {
    help_requested = false;
    out_path.clear();
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help" || arg == "-help") {
            help_requested = true;
        } else if ((arg == "-c" || arg == "-conf" || arg == "--conf" || arg == "-config" || arg == "--config") && i + 1 < argc) {
            out_path = argv[++i];
        } else if (arg.rfind("-conf=", 0) == 0 || arg.rfind("--conf=", 0) == 0 ||
                   arg.rfind("-config=", 0) == 0 || arg.rfind("--config=", 0) == 0 ||
                   arg.rfind("-c=", 0) == 0) {
            size_t eq = arg.find('=');
            out_path = arg.substr(eq + 1);
        }
    }
    return !out_path.empty();
}

std::string find_service_config_path(const std::string& service_filename, const std::string& explicit_path, bool& is_explicit) {
    if (!explicit_path.empty()) {
        is_explicit = true;
        return explicit_path;
    }
    is_explicit = false;

    std::vector<std::string> candidates = {
        service_filename,
    };
    const char* home = std::getenv("HOME");
    if (home) {
        candidates.push_back(std::string(home) + "/.stratum-local/" + service_filename);
    }
    candidates.push_back("/etc/stratum-local/" + service_filename);
    candidates.push_back("/etc/" + service_filename);

    // Also check shared stratum-local.conf
    candidates.push_back("stratum-local.conf");
    if (home) {
        candidates.push_back(std::string(home) + "/.stratum-local/stratum-local.conf");
    }
    candidates.push_back("/etc/stratum-local/stratum-local.conf");
    candidates.push_back("/etc/stratum-local.conf");

    for (const auto& candidate : candidates) {
        std::ifstream test(candidate);
        if (test.good()) {
            return candidate;
        }
    }
    return "";
}

struct ParsedLine {
    std::string key;
    std::string val;
};

bool parse_ini_key_val(const std::string& line, ParsedLine& out) {
    std::string t = trim(line);
    if (t.empty() || t[0] == '#' || t[0] == ';') return false;

    // Strip leading dashes
    while (!t.empty() && t[0] == '-') t = t.substr(1);
    t = trim(t);
    if (t.empty()) return false;

    size_t eq = t.find('=');
    if (eq != std::string::npos) {
        out.key = normalize_key(t.substr(0, eq));
        std::string raw_val = trim(t.substr(eq + 1));
        // Strip quotes
        if (raw_val.size() >= 2 && ((raw_val.front() == '"' && raw_val.back() == '"') ||
                                    (raw_val.front() == '\'' && raw_val.back() == '\''))) {
            raw_val = raw_val.substr(1, raw_val.size() - 2);
        }
        out.val = raw_val;
    } else {
        std::string lk = t;
        for (auto& c : lk) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lk.rfind("no-", 0) == 0 || lk.rfind("no_", 0) == 0) {
            out.key = normalize_key(t.substr(3));
            out.val = "0";
        } else if (lk.rfind("no", 0) == 0 && lk.size() > 2) {
            out.key = normalize_key(t.substr(2));
            out.val = "0";
        } else {
            out.key = normalize_key(t);
            out.val = "1";
        }
    }
    return true;
}

bool is_shared_config_file(const std::string& path) {
    if (path == "stratum-local.conf") return true;
    if (path.size() >= 19 && path.compare(path.size() - 19, 19, "/stratum-local.conf") == 0) return true;
    if (path.size() >= 19 && path.compare(path.size() - 19, 19, "\\stratum-local.conf") == 0) return true;
    return false;
}

bool is_service_section_active(const std::string& section, const std::vector<std::string>& aliases, bool is_dedicated_file) {
    if (section.empty()) {
        return is_dedicated_file;
    }
    std::string norm_sec;
    for (char c : section) {
        if (c != '-' && c != '_') norm_sec.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    for (const auto& a : aliases) {
        std::string norm_a;
        for (char c : a) {
            if (c != '-' && c != '_') norm_a.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (norm_sec == norm_a) return true;
    }
    if (norm_sec == "common" || norm_sec == "general") {
        return true;
    }
    if (is_dedicated_file && (norm_sec == "main" || norm_sec == "server" || norm_sec == "service")) {
        return true;
    }
    return false;
}

SplitterRouteConfig parse_splitter_route_spec(const std::string& spec) {
    SplitterRouteConfig route;
    auto eq_pos = spec.find('=');
    if (eq_pos != std::string::npos) {
        std::string prefix = spec.substr(0, eq_pos);
        std::string uri = spec.substr(eq_pos + 1);
        route.endpoint = Endpoint::parse(uri);
        if (prefix.rfind("tag:", 0) == 0) {
            route.tag = prefix.substr(4);
        } else if (prefix.rfind("weight:", 0) == 0) {
            route.weight = std::stod(prefix.substr(7));
        } else {
            route.tag = prefix;
        }
    } else {
        route.endpoint = Endpoint::parse(spec);
    }
    return route;
}

struct CliOption {
    std::string key;
    std::string norm_key;
    std::string val;
    bool has_val = false;
};

bool parse_cli_opt(int& i, int argc, char* argv[], CliOption& opt) {
    if (i >= argc) return false;
    std::string arg = argv[i];
    if (arg.empty() || arg[0] != '-') return false;

    size_t dash_count = 0;
    while (dash_count < arg.size() && arg[dash_count] == '-') {
        dash_count++;
    }
    if (dash_count == arg.size()) return false;
    std::string s = arg.substr(dash_count);

    size_t eq = s.find('=');
    if (eq != std::string::npos) {
        opt.key = s.substr(0, eq);
        opt.norm_key = normalize_key(opt.key);
        opt.val = s.substr(eq + 1);
        opt.has_val = true;
        return true;
    }

    opt.key = s;
    opt.norm_key = normalize_key(opt.key);

    if (i + 1 < argc && (argv[i + 1][0] != '-' || (argv[i + 1][1] >= '0' && argv[i + 1][1] <= '9'))) {
        opt.val = argv[++i];
        opt.has_val = true;
    } else {
        opt.val = "1";
        opt.has_val = false;
    }
    return true;
}

bool parse_common_setting(
    const std::string& norm_key,
    const std::string& val,
    VardiffConfig& vardiff,
    uint32_t& timeout_sec,
    uint64_t& nominal_hashrate,
    std::string& user_agent) {

    if (norm_key == "targetinterval") {
        try { vardiff.target_share_interval_s = std::stod(val); } catch (...) {}
        return true;
    } else if (norm_key == "mindiff") {
        try { vardiff.min_difficulty = std::stod(val); } catch (...) {}
        return true;
    } else if (norm_key == "maxdiff") {
        try { vardiff.max_difficulty = std::stod(val); } catch (...) {}
        return true;
    } else if (norm_key == "initialdiff" || norm_key == "d") {
        try { vardiff.initial_difficulty = std::stod(val); } catch (...) {}
        return true;
    } else if (norm_key == "dampening") {
        try { vardiff.dampening_factor = std::stod(val); } catch (...) {}
        return true;
    } else if (norm_key == "timeout" || norm_key == "t") {
        try { timeout_sec = static_cast<uint32_t>(std::stoul(val)); } catch (...) {}
        return true;
    } else if (norm_key == "hashrate") {
        try { nominal_hashrate = std::stoull(val); } catch (...) {}
        return true;
    } else if (norm_key == "useragent") {
        user_agent = val;
        return true;
    }
    return false;
}



} // anonymous namespace

bool load_observer_config(int argc, char* argv[], ObserverConfig& config, std::string& err_msg) {
    bool help_requested = false;
    std::string explicit_path;
    extract_cli_conf(argc, argv, explicit_path, help_requested);

    if (help_requested) {
        std::cout << "Usage: stratum-observer [options]\n\n"
                  << "Stratum Local Observability & Telemetry Gateway (stratum-observer)\n\n"
                  << "Configuration File (Bitcoin Core INI style):\n"
                  << "  -c, --config <path>          Path to configuration file\n"
                  << "                               (default search: ./stratum-observer.conf,\n"
                  << "                                ~/.stratum-local/stratum-observer.conf,\n"
                  << "                                /etc/stratum-local/stratum-observer.conf,\n"
                  << "                                or [observer] in stratum-local.conf)\n\n"
                  << "Options:\n"
                  << "  -u, --upstream <host[:port]> Host/IP and optional port of upstream stratum-locald\n"
                  << "                               (default: 127.0.0.1:3332)\n"
                  << "  -l, --listen <[ip:]port>     HTTP / WebSocket bind IP and port (default: 0.0.0.0:8080)\n"
                  << "      --enable-json-mining     Allow clients to submit mining shares over JSON WebSocket\n"
                  << "      --allowed-origins <list> Comma-separated list of allowed HTTP origins\n"
                  << "      --log-level <level>      Log level: debug, info, warn, error (default: info)\n"
                  << "  -h, --help                   Display this help message\n";
        err_msg = "help";
        return false;
    }

    bool is_explicit = false;
    std::string conf_path = find_service_config_path("stratum-observer.conf", explicit_path, is_explicit);

    if (!conf_path.empty()) {
        std::ifstream f(conf_path);
        if (!f.is_open()) {
            if (is_explicit) {
                err_msg = "unable to open specified config file: " + conf_path;
                return false;
            }
        } else {
            config.config_file_path = conf_path;
            bool is_dedicated = !is_shared_config_file(conf_path);
            std::vector<std::string> aliases = {"observer"};
            std::string current_section;
            bool active = is_service_section_active(current_section, aliases, is_dedicated);

            std::string line;
            while (std::getline(f, line)) {
                std::string t = trim(line);
                if (t.empty() || t[0] == '#' || t[0] == ';') continue;
                if (t.front() == '[' && t.back() == ']') {
                    current_section = trim(t.substr(1, t.size() - 2));
                    active = is_service_section_active(current_section, aliases, is_dedicated);
                    continue;
                }
                if (!active) continue;

                ParsedLine pl;
                if (!parse_ini_key_val(t, pl)) continue;

                if (pl.key == "upstream") {
                    size_t c = pl.val.rfind(':');
                    if (c != std::string::npos) {
                        config.upstream_host = pl.val.substr(0, c);
                        config.upstream_port = static_cast<uint16_t>(std::stoi(pl.val.substr(c + 1)));
                    } else {
                        config.upstream_host = pl.val;
                    }
                } else if (pl.key == "listen") {
                    size_t c = pl.val.rfind(':');
                    if (c != std::string::npos) {
                        config.bind_address = pl.val.substr(0, c);
                        config.http_port = static_cast<uint16_t>(std::stoi(pl.val.substr(c + 1)));
                    } else {
                        try {
                            config.http_port = static_cast<uint16_t>(std::stoi(pl.val));
                        } catch (...) {
                            config.bind_address = pl.val;
                        }
                    }
                } else if (pl.key == "port") {
                    config.http_port = static_cast<uint16_t>(std::stoi(pl.val));
                } else if (pl.key == "bind") {
                    config.bind_address = pl.val;
                } else if (pl.key == "enablejsonmining" || pl.key == "jsonmining") {
                    bool b = false;
                    parse_bool_val(pl.val, b);
                    config.enable_json_mining = b;
                } else if (pl.key == "allowedorigins") {
                    std::stringstream ss(pl.val);
                    std::string item;
                    while (std::getline(ss, item, ',')) {
                        std::string clean = trim(item);
                        if (!clean.empty()) config.allowed_origins.push_back(clean);
                    }
                } else if (pl.key == "loglevel") {
                    config.log_level = parse_log_level(pl.val);
                }
            }
        }
    }

    // CLI overrides
    for (int i = 1; i < argc; ++i) {
        CliOption opt;
        if (!parse_cli_opt(i, argc, argv, opt)) continue;
        if (opt.norm_key == "c" || opt.norm_key == "config") continue;

        if (opt.norm_key == "u" || opt.norm_key == "upstream") {
            size_t c = opt.val.rfind(':');
            if (c != std::string::npos) {
                config.upstream_host = opt.val.substr(0, c);
                config.upstream_port = static_cast<uint16_t>(std::stoi(opt.val.substr(c + 1)));
            } else {
                config.upstream_host = opt.val;
            }
        } else if (opt.norm_key == "l" || opt.norm_key == "listen") {
            size_t c = opt.val.rfind(':');
            if (c != std::string::npos) {
                config.bind_address = opt.val.substr(0, c);
                config.http_port = static_cast<uint16_t>(std::stoi(opt.val.substr(c + 1)));
            } else {
                try {
                    config.http_port = static_cast<uint16_t>(std::stoi(opt.val));
                } catch (...) {
                    config.bind_address = opt.val;
                }
            }
        } else if (opt.norm_key == "port") {
            config.http_port = static_cast<uint16_t>(std::stoi(opt.val));
        } else if (opt.norm_key == "bind") {
            config.bind_address = opt.val;
        } else if (opt.norm_key == "enablejsonmining") {
            bool b = true;
            parse_bool_val(opt.val, b);
            config.enable_json_mining = b;
        } else if (opt.norm_key == "noenablejsonmining") {
            config.enable_json_mining = false;
        } else if (opt.norm_key == "allowedorigins") {
            std::stringstream ss(opt.val);
            std::string item;
            while (std::getline(ss, item, ',')) {
                std::string clean = trim(item);
                if (!clean.empty()) config.allowed_origins.push_back(clean);
            }
        } else if (opt.norm_key == "loglevel") {
            config.log_level = parse_log_level(opt.val);
        }
    }

    return true;
}

bool load_sv1_proxy_config(int argc, char* argv[], Sv1ProxyConfig& config, std::string& err_msg) {
    bool help_requested = false;
    std::string explicit_path;
    extract_cli_conf(argc, argv, explicit_path, help_requested);

    if (help_requested) {
        std::cout << "Usage: stratum-sv1-proxy [options]\n\n"
                  << "Stratum SV1 Bidirectional Proxy (stratum-sv1-proxy)\n"
                  << "Bridges between modern Stratum Local (Cap'n Proto) and legacy Stratum V1 (JSON-RPC).\n\n"
                  << "Configuration File (Bitcoin Core INI style):\n"
                  << "  -c, --config <path>          Path to configuration file\n"
                  << "                               (default search: ./stratum-sv1-proxy.conf,\n"
                  << "                                ~/.stratum-local/stratum-sv1-proxy.conf,\n"
                  << "                                /etc/stratum-local/stratum-sv1-proxy.conf,\n"
                  << "                                or [sv1-proxy] in stratum-local.conf)\n\n"
                  << "Operational Modes:\n"
                  << "  -m, --mode <mode>            'downstream', 'upstream', or 'auto' (default: auto)\n\n"
                  << "Options:\n"
                  << "  -u, --upstream <endpoint>    Upstream endpoint\n"
                  << "                               Mode A default: 127.0.0.1:3332 (stratum-locald)\n"
                  << "                               Mode B example: stratum+tcp://pool.example.com:3333\n"
                  << "  -l, --listen <host:port>     Downstream listen address (default: 0.0.0.0:3333)\n"
                  << "      --user <username>        Worker username for Mode B pool authentication\n"
                  << "      --pass <password>        Worker password for Mode B pool (default: 'x')\n"
                  << "      --extranonce2-size <n>   Extranonce2 byte size: 2 or 4 (default: 2)\n"
                  << "  -d, --initial-diff <diff>    Initial vardiff difficulty (default: 1.0)\n"
                  << "  -t, --timeout <seconds>      Miner inactivity timeout in seconds (default: 180)\n"
                  << "      --target-interval <sec>  Target share submission interval in seconds (default: 10.0)\n"
                  << "      --min-diff <diff>        Minimum vardiff share difficulty (default: 1.0)\n"
                  << "      --max-diff <diff>        Maximum vardiff share difficulty (default: 1e12)\n"
                  << "      --hashrate <H/s>         Nominal pool/proxy hashrate in H/s (default: 0)\n"
                  << "      --user-agent <string>    Custom user agent string for upstream connection\n"
                  << "      --log-level <level>      Log level: debug, info, warn, error (default: info)\n"
                  << "  -h, --help                   Display this help message\n";
        err_msg = "help";
        return false;
    }

    bool is_explicit = false;
    std::string conf_path = find_service_config_path("stratum-sv1-proxy.conf", explicit_path, is_explicit);

    if (!conf_path.empty()) {
        std::ifstream f(conf_path);
        if (!f.is_open()) {
            if (is_explicit) {
                err_msg = "unable to open specified config file: " + conf_path;
                return false;
            }
        } else {
            config.config_file_path = conf_path;
            bool is_dedicated = !is_shared_config_file(conf_path);
            std::vector<std::string> aliases = {"sv1-proxy", "sv1proxy", "sv1"};
            std::string current_section;
            bool active = is_service_section_active(current_section, aliases, is_dedicated);

            std::string line;
            while (std::getline(f, line)) {
                std::string t = trim(line);
                if (t.empty() || t[0] == '#' || t[0] == ';') continue;
                if (t.front() == '[' && t.back() == ']') {
                    current_section = trim(t.substr(1, t.size() - 2));
                    active = is_service_section_active(current_section, aliases, is_dedicated);
                    continue;
                }
                if (!active) continue;

                ParsedLine pl;
                if (!parse_ini_key_val(t, pl)) continue;

                if (parse_common_setting(pl.key, pl.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
                    config.initial_diff = config.vardiff.initial_difficulty;
                    continue;
                }

                if (pl.key == "mode") {
                    config.mode = pl.val;
                } else if (pl.key == "upstream") {
                    config.upstream = pl.val;
                } else if (pl.key == "listen") {
                    config.listen = pl.val;
                } else if (pl.key == "user") {
                    config.user = pl.val;
                } else if (pl.key == "pass") {
                    config.pass = pl.val;
                } else if (pl.key == "extranonce2size") {
                    config.extranonce2_size = static_cast<uint8_t>(std::stoi(pl.val));
                } else if (pl.key == "loglevel") {
                    config.log_level = parse_log_level(pl.val);
                }
            }
        }
    }

    // CLI overrides
    for (int i = 1; i < argc; ++i) {
        CliOption opt;
        if (!parse_cli_opt(i, argc, argv, opt)) continue;
        if (opt.norm_key == "c" || opt.norm_key == "config") continue;

        if (parse_common_setting(opt.norm_key, opt.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
            config.initial_diff = config.vardiff.initial_difficulty;
            continue;
        }

        if (opt.norm_key == "m" || opt.norm_key == "mode") {
            config.mode = opt.val;
        } else if (opt.norm_key == "u" || opt.norm_key == "upstream") {
            config.upstream = opt.val;
        } else if (opt.norm_key == "l" || opt.norm_key == "listen") {
            config.listen = opt.val;
        } else if (opt.norm_key == "user") {
            config.user = opt.val;
        } else if (opt.norm_key == "pass") {
            config.pass = opt.val;
        } else if (opt.norm_key == "extranonce2size") {
            config.extranonce2_size = static_cast<uint8_t>(std::stoi(opt.val));
        } else if (opt.norm_key == "loglevel") {
            config.log_level = parse_log_level(opt.val);
        }
    }

    return true;
}

bool load_failover_config(int argc, char* argv[], FailoverConfig& config, std::string& err_msg) {
    bool help_requested = false;
    std::string explicit_path;
    extract_cli_conf(argc, argv, explicit_path, help_requested);

    if (help_requested) {
        std::cout << "Usage: stratum-failover [options]\n\n"
                  << "Stratum Failover & Template Arbiter (stratum-failover)\n\n"
                  << "Configuration File (Bitcoin Core INI style):\n"
                  << "  -c, --config <path>          Path to configuration file\n"
                  << "                               (default search: ./stratum-failover.conf,\n"
                  << "                                ~/.stratum-local/stratum-failover.conf,\n"
                  << "                                /etc/stratum-local/stratum-failover.conf,\n"
                  << "                                or [failover] in stratum-local.conf)\n\n"
                  << "Options:\n"
                  << "  -u, --upstream <uri>         Upstream endpoint (can specify multiple times in priority order)\n"
                  << "                               e.g. tcp://127.0.0.1:3332 or unix:///run/bitcoin/mining.sock\n"
                  << "  -l, --listen <uri>           Downstream listen endpoint (default: tcp://0.0.0.0:3332)\n"
                  << "  -p, --policy <policy>        Arbitration policy: hot, cold, race-to-tip, highest-reward\n"
                  << "                               (default: hot)\n"
                  << "  -d, --initial-diff <diff>    Initial vardiff difficulty (default: 1.0)\n"
                  << "  -t, --timeout <seconds>      Miner inactivity timeout in seconds (default: 180)\n"
                  << "      --target-interval <sec>  Target share submission interval in seconds (default: 10.0)\n"
                  << "      --min-diff <diff>        Minimum vardiff share difficulty (default: 1.0)\n"
                  << "      --max-diff <diff>        Maximum vardiff share difficulty (default: 1e12)\n"
                  << "      --hashrate <H/s>         Nominal hashrate in H/s (0 = auto/relay mode)\n"
                  << "      --user-agent <string>    Custom user agent string for upstream connection\n"
                  << "      --log-level <level>      DEBUG, INFO, WARN, ERROR (default: INFO)\n"
                  << "  -h, --help                   Display this help message\n";
        err_msg = "help";
        return false;
    }

    bool is_explicit = false;
    std::string conf_path = find_service_config_path("stratum-failover.conf", explicit_path, is_explicit);

    if (!conf_path.empty()) {
        std::ifstream f(conf_path);
        if (!f.is_open()) {
            if (is_explicit) {
                err_msg = "unable to open specified config file: " + conf_path;
                return false;
            }
        } else {
            config.config_file_path = conf_path;
            bool is_dedicated = !is_shared_config_file(conf_path);
            std::vector<std::string> aliases = {"failover"};
            std::string current_section;
            bool active = is_service_section_active(current_section, aliases, is_dedicated);

            std::string line;
            while (std::getline(f, line)) {
                std::string t = trim(line);
                if (t.empty() || t[0] == '#' || t[0] == ';') continue;
                if (t.front() == '[' && t.back() == ']') {
                    current_section = trim(t.substr(1, t.size() - 2));
                    active = is_service_section_active(current_section, aliases, is_dedicated);
                    continue;
                }
                if (!active) continue;

                ParsedLine pl;
                if (!parse_ini_key_val(t, pl)) continue;

                if (parse_common_setting(pl.key, pl.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
                    continue;
                }

                if (pl.key == "upstream") {
                    config.upstreams.push_back(Endpoint::parse(pl.val));
                } else if (pl.key == "listen") {
                    config.listen_endpoint = Endpoint::parse(pl.val);
                } else if (pl.key == "policy") {
                    std::string p = normalize_key(pl.val);
                    if (p == "hot" || p == "hotstandby") config.policy = FailoverPolicy::HOT_STANDBY;
                    else if (p == "cold" || p == "coldstandby") config.policy = FailoverPolicy::COLD_STANDBY;
                    else if (p == "racetotip") config.policy = FailoverPolicy::RACE_TO_TIP;
                    else if (p == "highestreward") config.policy = FailoverPolicy::HIGHEST_REWARD;
                    else {
                        err_msg = "unknown policy: " + pl.val;
                        return false;
                    }
                } else if (pl.key == "loglevel") {
                    config.log_level = parse_log_level(pl.val);
                }
            }
        }
    }

    bool cli_upstreams_set = false;
    for (int i = 1; i < argc; ++i) {
        CliOption opt;
        if (!parse_cli_opt(i, argc, argv, opt)) continue;
        if (opt.norm_key == "c" || opt.norm_key == "config") continue;

        if (parse_common_setting(opt.norm_key, opt.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
            continue;
        }

        if (opt.norm_key == "u" || opt.norm_key == "upstream") {
            if (!cli_upstreams_set) {
                config.upstreams.clear();
                cli_upstreams_set = true;
            }
            config.upstreams.push_back(Endpoint::parse(opt.val));
        } else if (opt.norm_key == "l" || opt.norm_key == "listen") {
            config.listen_endpoint = Endpoint::parse(opt.val);
        } else if (opt.norm_key == "p" || opt.norm_key == "policy") {
            std::string p = normalize_key(opt.val);
            if (p == "hot" || p == "hotstandby") config.policy = FailoverPolicy::HOT_STANDBY;
            else if (p == "cold" || p == "coldstandby") config.policy = FailoverPolicy::COLD_STANDBY;
            else if (p == "racetotip") config.policy = FailoverPolicy::RACE_TO_TIP;
            else if (p == "highestreward") config.policy = FailoverPolicy::HIGHEST_REWARD;
            else {
                err_msg = "unknown policy: " + opt.val;
                return false;
            }
        } else if (opt.norm_key == "loglevel") {
            config.log_level = parse_log_level(opt.val);
        }
    }

    if (config.upstreams.empty()) {
        config.upstreams.push_back(Endpoint::parse("tcp://127.0.0.1:3332"));
    }

    return true;
}

bool load_splitter_config(int argc, char* argv[], SplitterConfig& config, std::string& err_msg) {
    bool help_requested = false;
    std::string explicit_path;
    extract_cli_conf(argc, argv, explicit_path, help_requested);

    if (help_requested) {
        std::cout << "Usage: stratum-splitter [options]\n\n"
                  << "Stratum Hashrate Splitter & Fleet Router (stratum-splitter)\n\n"
                  << "Configuration File (Bitcoin Core INI style):\n"
                  << "  -c, --config <path>          Path to configuration file\n"
                  << "                               (default search: ./stratum-splitter.conf,\n"
                  << "                                ~/.stratum-local/stratum-splitter.conf,\n"
                  << "                                /etc/stratum-local/stratum-splitter.conf,\n"
                  << "                                or [splitter] in stratum-local.conf)\n\n"
                  << "Options:\n"
                  << "  -r, --route <spec>           Define route upstream:\n"
                  << "                               e.g. 'tag:solo=tcp://127.0.0.1:3332'\n"
                  << "                               e.g. 'tag:ocean=unix:///run/bitcoin/ocean.sock'\n"
                  << "                               e.g. 'weight:70=tcp://pool-a.org:3332'\n"
                  << "                               e.g. 'weight:30=tcp://pool-b.org:3332'\n"
                  << "  -l, --listen <uri>           Downstream listen endpoint (default: tcp://0.0.0.0:3332)\n"
                  << "  -d, --initial-diff <diff>    Initial vardiff difficulty (default: 1.0)\n"
                  << "  -t, --timeout <seconds>      Miner inactivity timeout in seconds (default: 180)\n"
                  << "      --target-interval <sec>  Target share submission interval in seconds (default: 10.0)\n"
                  << "      --min-diff <diff>        Minimum vardiff share difficulty (default: 1.0)\n"
                  << "      --max-diff <diff>        Maximum vardiff share difficulty (default: 1e12)\n"
                  << "      --hashrate <H/s>         Nominal hashrate in H/s (0 = auto/relay mode)\n"
                  << "      --user-agent <string>    Custom user agent string for upstream connection\n"
                  << "      --log-level <level>      DEBUG, INFO, WARN, ERROR (default: INFO)\n"
                  << "  -h, --help                   Display this help message\n";
        err_msg = "help";
        return false;
    }

    bool is_explicit = false;
    std::string conf_path = find_service_config_path("stratum-splitter.conf", explicit_path, is_explicit);

    if (!conf_path.empty()) {
        std::ifstream f(conf_path);
        if (!f.is_open()) {
            if (is_explicit) {
                err_msg = "unable to open specified config file: " + conf_path;
                return false;
            }
        } else {
            config.config_file_path = conf_path;
            bool is_dedicated = !is_shared_config_file(conf_path);
            std::vector<std::string> aliases = {"splitter"};
            std::string current_section;
            bool active = is_service_section_active(current_section, aliases, is_dedicated);

            std::string line;
            while (std::getline(f, line)) {
                std::string t = trim(line);
                if (t.empty() || t[0] == '#' || t[0] == ';') continue;
                if (t.front() == '[' && t.back() == ']') {
                    current_section = trim(t.substr(1, t.size() - 2));
                    active = is_service_section_active(current_section, aliases, is_dedicated);
                    continue;
                }
                if (!active) continue;

                ParsedLine pl;
                if (!parse_ini_key_val(t, pl)) continue;

                if (parse_common_setting(pl.key, pl.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
                    continue;
                }

                if (pl.key == "route") {
                    config.routes.push_back(parse_splitter_route_spec(pl.val));
                } else if (pl.key == "listen") {
                    config.listen_endpoint = Endpoint::parse(pl.val);
                } else if (pl.key == "loglevel") {
                    config.log_level = parse_log_level(pl.val);
                }
            }
        }
    }

    bool cli_routes_set = false;
    for (int i = 1; i < argc; ++i) {
        CliOption opt;
        if (!parse_cli_opt(i, argc, argv, opt)) continue;
        if (opt.norm_key == "c" || opt.norm_key == "config") continue;

        if (parse_common_setting(opt.norm_key, opt.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
            continue;
        }

        if (opt.norm_key == "r" || opt.norm_key == "route") {
            if (!cli_routes_set) {
                config.routes.clear();
                cli_routes_set = true;
            }
            config.routes.push_back(parse_splitter_route_spec(opt.val));
        } else if (opt.norm_key == "l" || opt.norm_key == "listen") {
            config.listen_endpoint = Endpoint::parse(opt.val);
        } else if (opt.norm_key == "loglevel") {
            config.log_level = parse_log_level(opt.val);
        }
    }

    if (config.routes.empty()) {
        config.routes.push_back({Endpoint::parse("tcp://127.0.0.1:3332"), "solo", 1.0});
        config.routes.push_back({Endpoint::parse("tcp://127.0.0.1:3333"), "ocean", 1.0});
    }

    return true;
}

bool load_pool_config(int argc, char* argv[], PoolConfig& config, std::string& err_msg) {
    bool help_requested = false;
    std::string explicit_path;
    extract_cli_conf(argc, argv, explicit_path, help_requested);

    if (help_requested) {
        std::cout << "Usage: stratum-pool [options]\n\n"
                  << "Stratum PPLNS Micro-Pool Coordinator (stratum-pool)\n\n"
                  << "Configuration File (Bitcoin Core INI style):\n"
                  << "  -c, --config <path>          Path to configuration file\n"
                  << "                               (default search: ./stratum-pool.conf,\n"
                  << "                                ~/.stratum-local/stratum-pool.conf,\n"
                  << "                                /etc/stratum-local/stratum-pool.conf,\n"
                  << "                                or [pool] in stratum-local.conf)\n\n"
                  << "Options:\n"
                  << "  -u, --upstream <uri>         Upstream Bitcoin node endpoint (default: tcp://127.0.0.1:3332)\n"
                  << "                               e.g. unix:///run/bitcoin/node.sock or tcp://127.0.0.1:8332\n"
                  << "  -l, --listen <uri>           Downstream miner listen endpoint (default: tcp://0.0.0.0:3333)\n"
                  << "      --fee <percent>          Pool fee percentage (e.g. 1.0 for 1%, default: 0.0)\n"
                  << "      --fee-address <addr>     Bitcoin address for pool fee rewards\n"
                  << "      --fallback-address <addr>Bitcoin address for 100% coinbase if window empty\n"
                  << "      --window-diff <diff>     PPLNS window cumulative difficulty capacity (default: 10000.0)\n"
                  << "  -d, --initial-diff <diff>    Initial vardiff difficulty for undeclared workers (default: 1.0)\n"
                  << "  -t, --timeout <seconds>      Miner inactivity timeout in seconds (default: 180)\n"
                  << "      --target-interval <sec>  Target share submission interval in seconds (default: 10.0)\n"
                  << "      --min-diff <diff>        Minimum vardiff share difficulty (default: 1.0)\n"
                  << "      --max-diff <diff>        Maximum vardiff share difficulty (default: 1e12)\n"
                  << "      --hashrate <H/s>         Nominal pool hashrate in H/s (default: 1000000000000)\n"
                  << "      --user-agent <string>    Custom user agent string for upstream connection\n"
                  << "      --log-level <level>      DEBUG, INFO, WARN, ERROR (default: INFO)\n"
                  << "  -h, --help                   Display this help message\n";
        err_msg = "help";
        return false;
    }

    bool is_explicit = false;
    std::string conf_path = find_service_config_path("stratum-pool.conf", explicit_path, is_explicit);

    if (!conf_path.empty()) {
        std::ifstream f(conf_path);
        if (!f.is_open()) {
            if (is_explicit) {
                err_msg = "unable to open specified config file: " + conf_path;
                return false;
            }
        } else {
            config.config_file_path = conf_path;
            bool is_dedicated = !is_shared_config_file(conf_path);
            std::vector<std::string> aliases = {"pool"};
            std::string current_section;
            bool active = is_service_section_active(current_section, aliases, is_dedicated);

            std::string line;
            while (std::getline(f, line)) {
                std::string t = trim(line);
                if (t.empty() || t[0] == '#' || t[0] == ';') continue;
                if (t.front() == '[' && t.back() == ']') {
                    current_section = trim(t.substr(1, t.size() - 2));
                    active = is_service_section_active(current_section, aliases, is_dedicated);
                    continue;
                }
                if (!active) continue;

                ParsedLine pl;
                if (!parse_ini_key_val(t, pl)) continue;

                if (parse_common_setting(pl.key, pl.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
                    config.vardiff_min_diff = config.vardiff.min_difficulty;
                    continue;
                }

                if (pl.key == "upstream") {
                    config.upstream_endpoint = Endpoint::parse(pl.val);
                } else if (pl.key == "listen") {
                    config.listen_endpoint = Endpoint::parse(pl.val);
                } else if (pl.key == "fee") {
                    try { config.pplns.pool_fee_percent = std::stod(pl.val); } catch (...) {}
                } else if (pl.key == "feeaddress") {
                    config.pplns.pool_fee_address = pl.val;
                } else if (pl.key == "fallbackaddress") {
                    config.pplns.fallback_address = pl.val;
                } else if (pl.key == "windowdiff") {
                    try { config.pplns.window_total_difficulty = std::stod(pl.val); } catch (...) {}
                } else if (pl.key == "loglevel") {
                    config.log_level = parse_log_level(pl.val);
                }
            }
        }
    }

    for (int i = 1; i < argc; ++i) {
        CliOption opt;
        if (!parse_cli_opt(i, argc, argv, opt)) continue;
        if (opt.norm_key == "c" || opt.norm_key == "config") continue;

        if (parse_common_setting(opt.norm_key, opt.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
            config.vardiff_min_diff = config.vardiff.min_difficulty;
            continue;
        }

        if (opt.norm_key == "u" || opt.norm_key == "upstream") {
            config.upstream_endpoint = Endpoint::parse(opt.val);
        } else if (opt.norm_key == "l" || opt.norm_key == "listen") {
            config.listen_endpoint = Endpoint::parse(opt.val);
        } else if (opt.norm_key == "fee") {
            try { config.pplns.pool_fee_percent = std::stod(opt.val); } catch (...) {}
        } else if (opt.norm_key == "feeaddress") {
            config.pplns.pool_fee_address = opt.val;
        } else if (opt.norm_key == "fallbackaddress") {
            config.pplns.fallback_address = opt.val;
        } else if (opt.norm_key == "windowdiff") {
            try { config.pplns.window_total_difficulty = std::stod(opt.val); } catch (...) {}
        } else if (opt.norm_key == "loglevel") {
            config.log_level = parse_log_level(opt.val);
        }
    }

    return true;
}

} // namespace stratum_local
