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

bool parse_common_ini_key(
    const std::string& key,
    const std::string& val,
    VardiffConfig& vardiff,
    uint32_t& timeout_sec,
    uint64_t& nominal_hashrate,
    std::string& user_agent) {

    if (key == "targetinterval" || key == "shareinterval" || key == "target_interval") {
        try { vardiff.target_share_interval_s = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "mindiff" || key == "mindifficulty" || key == "min_diff") {
        try { vardiff.min_difficulty = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "maxdiff" || key == "maxdifficulty" || key == "max_diff") {
        try { vardiff.max_difficulty = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "initialdiff" || key == "initialdifficulty" || key == "initial_diff" || key == "diff") {
        try { vardiff.initial_difficulty = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "dampening" || key == "vardiffdampening") {
        try { vardiff.dampening_factor = std::stod(val); } catch (...) {}
        return true;
    } else if (key == "timeout" || key == "inactivitytimeout" || key == "inactivity_timeout") {
        try { timeout_sec = static_cast<uint32_t>(std::stoul(val)); } catch (...) {}
        return true;
    } else if (key == "hashrate" || key == "nominalhashrate" || key == "nominal_hashrate") {
        try { nominal_hashrate = std::stoull(val); } catch (...) {}
        return true;
    } else if (key == "useragent" || key == "agent" || key == "user_agent") {
        user_agent = val;
        return true;
    }
    return false;
}

bool parse_common_cli_arg(
    int& i,
    int argc,
    char* argv[],
    VardiffConfig& vardiff,
    uint32_t& timeout_sec,
    uint64_t& nominal_hashrate,
    std::string& user_agent) {

    std::string arg = argv[i];
    if ((arg == "--target-interval" || arg == "-target-interval") && i + 1 < argc) {
        try { vardiff.target_share_interval_s = std::stod(argv[++i]); } catch (...) {}
        return true;
    } else if (arg.rfind("--target-interval=", 0) == 0) {
        try { vardiff.target_share_interval_s = std::stod(arg.substr(18)); } catch (...) {}
        return true;
    } else if ((arg == "--min-diff" || arg == "-min-diff") && i + 1 < argc) {
        try { vardiff.min_difficulty = std::stod(argv[++i]); } catch (...) {}
        return true;
    } else if (arg.rfind("--min-diff=", 0) == 0) {
        try { vardiff.min_difficulty = std::stod(arg.substr(11)); } catch (...) {}
        return true;
    } else if ((arg == "--max-diff" || arg == "-max-diff") && i + 1 < argc) {
        try { vardiff.max_difficulty = std::stod(argv[++i]); } catch (...) {}
        return true;
    } else if (arg.rfind("--max-diff=", 0) == 0) {
        try { vardiff.max_difficulty = std::stod(arg.substr(11)); } catch (...) {}
        return true;
    } else if ((arg == "--initial-diff" || arg == "-initial-diff" || arg == "--diff") && i + 1 < argc) {
        try { vardiff.initial_difficulty = std::stod(argv[++i]); } catch (...) {}
        return true;
    } else if (arg.rfind("--initial-diff=", 0) == 0) {
        try { vardiff.initial_difficulty = std::stod(arg.substr(15)); } catch (...) {}
        return true;
    } else if (arg.rfind("--diff=", 0) == 0) {
        try { vardiff.initial_difficulty = std::stod(arg.substr(7)); } catch (...) {}
        return true;
    } else if ((arg == "--dampening" || arg == "-dampening") && i + 1 < argc) {
        try { vardiff.dampening_factor = std::stod(argv[++i]); } catch (...) {}
        return true;
    } else if (arg.rfind("--dampening=", 0) == 0) {
        try { vardiff.dampening_factor = std::stod(arg.substr(12)); } catch (...) {}
        return true;
    } else if ((arg == "--timeout" || arg == "-timeout") && i + 1 < argc) {
        try { timeout_sec = static_cast<uint32_t>(std::stoul(argv[++i])); } catch (...) {}
        return true;
    } else if (arg.rfind("--timeout=", 0) == 0) {
        try { timeout_sec = static_cast<uint32_t>(std::stoul(arg.substr(10))); } catch (...) {}
        return true;
    } else if ((arg == "--hashrate" || arg == "--nominal-hashrate") && i + 1 < argc) {
        try { nominal_hashrate = std::stoull(argv[++i]); } catch (...) {}
        return true;
    } else if (arg.rfind("--hashrate=", 0) == 0) {
        try { nominal_hashrate = std::stoull(arg.substr(11)); } catch (...) {}
        return true;
    } else if (arg.rfind("--nominal-hashrate=", 0) == 0) {
        try { nominal_hashrate = std::stoull(arg.substr(19)); } catch (...) {}
        return true;
    } else if ((arg == "--user-agent" || arg == "-user-agent") && i + 1 < argc) {
        user_agent = argv[++i];
        return true;
    } else if (arg.rfind("--user-agent=", 0) == 0) {
        user_agent = arg.substr(13);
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
                  << "  -c, -conf, --conf, --config <path>  Path to configuration file\n"
                  << "                                      (default search: ./stratum-observer.conf,\n"
                  << "                                       ~/.stratum-local/stratum-observer.conf,\n"
                  << "                                       /etc/stratum-local/stratum-observer.conf,\n"
                  << "                                       or [observer] in stratum-local.conf)\n\n"
                  << "Options:\n"
                  << "  -u, --upstream <host[:port]> Host/IP and optional port of upstream stratum-locald\n"
                  << "                               (default: 127.0.0.1:3332)\n"
                  << "  -p, --upstream-port <port>   Port of upstream stratum-locald (default: 3332)\n"
                  << "  -port, --port <port>         HTTP / WebSocket listening port (default: 8080)\n"
                  << "  -bind, --bind <ip>           Bind address for HTTP / WebSocket server (default: 0.0.0.0)\n"
                  << "  --enable-json-mining         Allow clients to submit mining shares over JSON WebSocket\n"
                  << "  --allowed-origins <origins>  Comma-separated list of allowed HTTP origins\n"
                  << "  --log-level <level>          Log level: debug, info, warn, error (default: info)\n"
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

                if (pl.key == "upstream" || pl.key == "upstreamhost") {
                    size_t c = pl.val.rfind(':');
                    if (c != std::string::npos) {
                        config.upstream_host = pl.val.substr(0, c);
                        config.upstream_port = static_cast<uint16_t>(std::stoi(pl.val.substr(c + 1)));
                    } else {
                        config.upstream_host = pl.val;
                    }
                } else if (pl.key == "upstreamport") {
                    config.upstream_port = static_cast<uint16_t>(std::stoi(pl.val));
                } else if (pl.key == "port" || pl.key == "httpport") {
                    config.http_port = static_cast<uint16_t>(std::stoi(pl.val));
                } else if (pl.key == "bind" || pl.key == "bindaddress") {
                    config.bind_address = pl.val;
                } else if (pl.key == "enablejsonmining" || pl.key == "jsonmining") {
                    bool b = false;
                    parse_bool_val(pl.val, b);
                    config.enable_json_mining = b;
                } else if (pl.key == "allowedorigins" || pl.key == "allowedorigin") {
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
        std::string arg = argv[i];
        if (arg == "-c" || arg == "-conf" || arg == "--conf" || arg == "-config" || arg == "--config") {
            if (i + 1 < argc) ++i;
            continue;
        }
        if (arg.rfind("-conf=", 0) == 0 || arg.rfind("--conf=", 0) == 0 ||
            arg.rfind("-config=", 0) == 0 || arg.rfind("--config=", 0) == 0 ||
            arg.rfind("-c=", 0) == 0) {
            continue;
        }
        if ((arg == "-u" || arg == "--upstream" || arg == "-upstream") && i + 1 < argc) {
            std::string val = argv[++i];
            size_t c = val.rfind(':');
            if (c != std::string::npos) {
                config.upstream_host = val.substr(0, c);
                config.upstream_port = static_cast<uint16_t>(std::stoi(val.substr(c + 1)));
            } else {
                config.upstream_host = val;
            }
        } else if (arg.rfind("-u=", 0) == 0 || arg.rfind("--upstream=", 0) == 0 || arg.rfind("-upstream=", 0) == 0) {
            size_t eq = arg.find('=');
            std::string val = arg.substr(eq + 1);
            size_t c = val.rfind(':');
            if (c != std::string::npos) {
                config.upstream_host = val.substr(0, c);
                config.upstream_port = static_cast<uint16_t>(std::stoi(val.substr(c + 1)));
            } else {
                config.upstream_host = val;
            }
        } else if ((arg == "-upstream-host" || arg == "--upstream-host") && i + 1 < argc) {
            config.upstream_host = argv[++i];
        } else if (arg.rfind("-upstream-host=", 0) == 0 || arg.rfind("--upstream-host=", 0) == 0) {
            config.upstream_host = arg.substr(arg.find('=') + 1);
        } else if ((arg == "-upstream-port" || arg == "--upstream-port" || arg == "-p" || arg == "--p") && i + 1 < argc) {
            config.upstream_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg.rfind("-upstream-port=", 0) == 0 || arg.rfind("--upstream-port=", 0) == 0) {
            config.upstream_port = static_cast<uint16_t>(std::stoi(arg.substr(arg.find('=') + 1)));
        } else if ((arg == "-port" || arg == "--port" || arg == "-http-port" || arg == "--http-port") && i + 1 < argc) {
            config.http_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg.rfind("-port=", 0) == 0 || arg.rfind("--port=", 0) == 0 ||
                   arg.rfind("-http-port=", 0) == 0 || arg.rfind("--http-port=", 0) == 0) {
            config.http_port = static_cast<uint16_t>(std::stoi(arg.substr(arg.find('=') + 1)));
        } else if ((arg == "-bind" || arg == "--bind") && i + 1 < argc) {
            config.bind_address = argv[++i];
        } else if (arg.rfind("-bind=", 0) == 0 || arg.rfind("--bind=", 0) == 0) {
            config.bind_address = arg.substr(arg.find('=') + 1);
        } else if (arg == "-enable-json-mining" || arg == "--enable-json-mining") {
            config.enable_json_mining = true;
        } else if (arg == "-no-enable-json-mining" || arg == "--no-enable-json-mining") {
            config.enable_json_mining = false;
        } else if ((arg == "-allowed-origins" || arg == "--allowed-origins") && i + 1 < argc) {
            std::stringstream ss(argv[++i]);
            std::string item;
            while (std::getline(ss, item, ',')) {
                std::string clean = trim(item);
                if (!clean.empty()) config.allowed_origins.push_back(clean);
            }
        } else if (arg.rfind("-allowed-origins=", 0) == 0 || arg.rfind("--allowed-origins=", 0) == 0) {
            std::stringstream ss(arg.substr(arg.find('=') + 1));
            std::string item;
            while (std::getline(ss, item, ',')) {
                std::string clean = trim(item);
                if (!clean.empty()) config.allowed_origins.push_back(clean);
            }
        } else if ((arg == "--log-level" || arg == "-log-level") && i + 1 < argc) {
            config.log_level = parse_log_level(argv[++i]);
        } else if (arg.rfind("--log-level=", 0) == 0 || arg.rfind("-log-level=", 0) == 0) {
            config.log_level = parse_log_level(arg.substr(arg.find('=') + 1));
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
                  << "  -c, -conf, --conf, --config <path>  Path to configuration file\n"
                  << "                                      (default search: ./stratum-sv1-proxy.conf,\n"
                  << "                                       ~/.stratum-local/stratum-sv1-proxy.conf,\n"
                  << "                                       /etc/stratum-local/stratum-sv1-proxy.conf,\n"
                  << "                                       or [sv1-proxy] in stratum-local.conf)\n\n"
                  << "Operational Modes:\n"
                  << "  --mode downstream            (Mode A: local upstream -> SV1 downstream ASIC gateway)\n"
                  << "  --mode upstream              (Mode B: SV1 upstream pool -> local downstream bridge)\n"
                  << "  --mode auto                  (Auto-select mode based on upstream scheme; default)\n\n"
                  << "Options:\n"
                  << "  --upstream <url|host:port>   Upstream endpoint\n"
                  << "                               Mode A default: 127.0.0.1:3332 (stratum-locald)\n"
                  << "                               Mode B example: stratum+tcp://pool.example.com:3333\n"
                  << "  --listen <host:port>         Downstream listen address\n"
                  << "                               Mode A default: 0.0.0.0:3333\n"
                  << "                               Mode B default: 0.0.0.0:3332\n"
                  << "  --user <username>            Worker username for Mode B pool authentication\n"
                  << "  --pass <password>            Worker password for Mode B pool (default: 'x')\n"
                  << "  --extranonce2-size <bytes>   Extranonce2 size in bytes for downstream SV1 (default: 2)\n"
                  << "  --diff, --initial-diff <diff>Initial difficulty for downstream miners (default: 1.0)\n"
                  << "  --min-diff <diff>            Minimum vardiff share difficulty (default: 1.0)\n"
                  << "  --max-diff <diff>            Maximum vardiff share difficulty (default: 1e12)\n"
                  << "  --target-interval <seconds>  Target share submission interval in seconds (default: 10.0)\n"
                  << "  --timeout <seconds>          Miner inactivity timeout in seconds (default: 180)\n"
                  << "  --hashrate <H/s>             Nominal hashrate in H/s (0 = auto/relay mode)\n"
                  << "  --user-agent <string>        Custom user agent string for upstream connection\n"
                  << "  --log-level <level>          Log level: debug, info, warn, error (default: info)\n"
                  << "  --help, -h                   Show this help message\n";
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

                if (parse_common_ini_key(pl.key, pl.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
                    config.initial_diff = config.vardiff.initial_difficulty;
                    continue;
                }

                if (pl.key == "mode") {
                    config.mode = pl.val;
                } else if (pl.key == "upstream") {
                    config.upstream = pl.val;
                } else if (pl.key == "listen" || pl.key == "bind") {
                    config.listen = pl.val;
                } else if (pl.key == "user" || pl.key == "username") {
                    config.user = pl.val;
                } else if (pl.key == "pass" || pl.key == "password") {
                    config.pass = pl.val;
                } else if (pl.key == "extranonce2size") {
                    config.extranonce2_size = static_cast<uint8_t>(std::stoi(pl.val));
                } else if (pl.key == "diff" || pl.key == "initialdiff") {
                    config.initial_diff = std::stod(pl.val);
                } else if (pl.key == "loglevel") {
                    config.log_level = parse_log_level(pl.val);
                }
            }
        }
    }

    // CLI overrides
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-c" || arg == "-conf" || arg == "--conf" || arg == "-config" || arg == "--config") {
            if (i + 1 < argc) ++i;
            continue;
        }
        if (arg.rfind("-conf=", 0) == 0 || arg.rfind("--conf=", 0) == 0 ||
            arg.rfind("-config=", 0) == 0 || arg.rfind("--config=", 0) == 0 ||
            arg.rfind("-c=", 0) == 0) {
            continue;
        }
        if (parse_common_cli_arg(i, argc, argv, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
            config.initial_diff = config.vardiff.initial_difficulty;
            continue;
        }
        if (arg == "--mode" && i + 1 < argc) {
            config.mode = argv[++i];
        } else if (arg.rfind("--mode=", 0) == 0) {
            config.mode = arg.substr(7);
        } else if (arg == "--upstream" && i + 1 < argc) {
            config.upstream = argv[++i];
        } else if (arg.rfind("--upstream=", 0) == 0) {
            config.upstream = arg.substr(11);
        } else if (arg == "--listen" && i + 1 < argc) {
            config.listen = argv[++i];
        } else if (arg.rfind("--listen=", 0) == 0) {
            config.listen = arg.substr(9);
        } else if (arg == "--user" && i + 1 < argc) {
            config.user = argv[++i];
        } else if (arg.rfind("--user=", 0) == 0) {
            config.user = arg.substr(7);
        } else if (arg == "--pass" && i + 1 < argc) {
            config.pass = argv[++i];
        } else if (arg.rfind("--pass=", 0) == 0) {
            config.pass = arg.substr(7);
        } else if (arg == "--extranonce2-size" && i + 1 < argc) {
            config.extranonce2_size = static_cast<uint8_t>(std::stoi(argv[++i]));
        } else if (arg.rfind("--extranonce2-size=", 0) == 0) {
            config.extranonce2_size = static_cast<uint8_t>(std::stoi(arg.substr(18)));
        } else if (arg == "--diff" && i + 1 < argc) {
            config.initial_diff = std::stod(argv[++i]);
        } else if (arg.rfind("--diff=", 0) == 0) {
            config.initial_diff = std::stod(arg.substr(7));
        } else if ((arg == "--log-level" || arg == "-log-level") && i + 1 < argc) {
            config.log_level = parse_log_level(argv[++i]);
        } else if (arg.rfind("--log-level=", 0) == 0 || arg.rfind("-log-level=", 0) == 0) {
            config.log_level = parse_log_level(arg.substr(arg.find('=') + 1));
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
                  << "  -c, -conf, --conf, --config <path>  Path to configuration file\n"
                  << "                                      (default search: ./stratum-failover.conf,\n"
                  << "                                       ~/.stratum-local/stratum-failover.conf,\n"
                  << "                                       /etc/stratum-local/stratum-failover.conf,\n"
                  << "                                       or [failover] in stratum-local.conf)\n\n"
                  << "Options:\n"
                  << "  -u, --upstream <uri>         Upstream endpoint (can specify multiple times in priority order)\n"
                  << "                               e.g. tcp://127.0.0.1:3332 or unix:///run/bitcoin/mining.sock\n"
                  << "  -l, --listen <uri>           Downstream listen endpoint (default: tcp://0.0.0.0:3332)\n"
                  << "  -p, --policy <policy>        Arbitration policy: hot, cold, race-to-tip, highest-reward\n"
                  << "                               (default: hot)\n"
                  << "      --target-interval <sec>  Target share submission interval in seconds (default: 10.0)\n"
                  << "      --min-diff <diff>        Minimum vardiff share difficulty (default: 1.0)\n"
                  << "      --max-diff <diff>        Maximum vardiff share difficulty (default: 1e12)\n"
                  << "      --initial-diff <diff>    Initial vardiff difficulty (default: 1.0)\n"
                  << "      --timeout <seconds>      Miner inactivity timeout in seconds (default: 180)\n"
                  << "      --hashrate <H/s>         Nominal hashrate in H/s (0 = auto/relay mode)\n"
                  << "      --user-agent <string>    Custom user agent string for upstream connection\n"
                  << "      --log-level <level>      DEBUG, INFO, WARN, ERROR (default: INFO)\n"
                  << "  -h, --help                   Show this help message\n";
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

                if (parse_common_ini_key(pl.key, pl.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
                    continue;
                }

                if (pl.key == "upstream") {
                    config.upstreams.push_back(Endpoint::parse(pl.val));
                } else if (pl.key == "listen") {
                    config.listen_endpoint = Endpoint::parse(pl.val);
                } else if (pl.key == "policy") {
                    if (pl.val == "hot") config.policy = FailoverPolicy::HOT_STANDBY;
                    else if (pl.val == "cold") config.policy = FailoverPolicy::COLD_STANDBY;
                    else if (pl.val == "race-to-tip" || pl.val == "racetotip") config.policy = FailoverPolicy::RACE_TO_TIP;
                    else if (pl.val == "highest-reward" || pl.val == "highestreward") config.policy = FailoverPolicy::HIGHEST_REWARD;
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
        std::string arg = argv[i];
        if (arg == "-c" || arg == "-conf" || arg == "--conf" || arg == "-config" || arg == "--config") {
            if (i + 1 < argc) ++i;
            continue;
        }
        if (arg.rfind("-conf=", 0) == 0 || arg.rfind("--conf=", 0) == 0 ||
            arg.rfind("-config=", 0) == 0 || arg.rfind("--config=", 0) == 0 ||
            arg.rfind("-c=", 0) == 0) {
            continue;
        }
        if (parse_common_cli_arg(i, argc, argv, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
            continue;
        }
        if ((arg == "-u" || arg == "--upstream") && i + 1 < argc) {
            if (!cli_upstreams_set) {
                config.upstreams.clear();
                cli_upstreams_set = true;
            }
            config.upstreams.push_back(Endpoint::parse(argv[++i]));
        } else if (arg.rfind("-u=", 0) == 0 || arg.rfind("--upstream=", 0) == 0) {
            if (!cli_upstreams_set) {
                config.upstreams.clear();
                cli_upstreams_set = true;
            }
            config.upstreams.push_back(Endpoint::parse(arg.substr(arg.find('=') + 1)));
        } else if ((arg == "-l" || arg == "--listen") && i + 1 < argc) {
            config.listen_endpoint = Endpoint::parse(argv[++i]);
        } else if (arg.rfind("-l=", 0) == 0 || arg.rfind("--listen=", 0) == 0) {
            config.listen_endpoint = Endpoint::parse(arg.substr(arg.find('=') + 1));
        } else if ((arg == "-p" || arg == "--policy") && i + 1 < argc) {
            std::string p = argv[++i];
            if (p == "hot") config.policy = FailoverPolicy::HOT_STANDBY;
            else if (p == "cold") config.policy = FailoverPolicy::COLD_STANDBY;
            else if (p == "race-to-tip" || p == "racetotip") config.policy = FailoverPolicy::RACE_TO_TIP;
            else if (p == "highest-reward" || p == "highestreward") config.policy = FailoverPolicy::HIGHEST_REWARD;
            else {
                err_msg = "unknown policy: " + p;
                return false;
            }
        } else if (arg.rfind("-p=", 0) == 0 || arg.rfind("--policy=", 0) == 0) {
            std::string p = arg.substr(arg.find('=') + 1);
            if (p == "hot") config.policy = FailoverPolicy::HOT_STANDBY;
            else if (p == "cold") config.policy = FailoverPolicy::COLD_STANDBY;
            else if (p == "race-to-tip" || p == "racetotip") config.policy = FailoverPolicy::RACE_TO_TIP;
            else if (p == "highest-reward" || p == "highestreward") config.policy = FailoverPolicy::HIGHEST_REWARD;
            else {
                err_msg = "unknown policy: " + p;
                return false;
            }
        } else if ((arg == "--log-level" || arg == "-log-level") && i + 1 < argc) {
            config.log_level = parse_log_level(argv[++i]);
        } else if (arg.rfind("--log-level=", 0) == 0 || arg.rfind("-log-level=", 0) == 0) {
            config.log_level = parse_log_level(arg.substr(arg.find('=') + 1));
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
                  << "  -c, -conf, --conf, --config <path>  Path to configuration file\n"
                  << "                                      (default search: ./stratum-splitter.conf,\n"
                  << "                                       ~/.stratum-local/stratum-splitter.conf,\n"
                  << "                                       /etc/stratum-local/stratum-splitter.conf,\n"
                  << "                                       or [splitter] in stratum-local.conf)\n\n"
                  << "Options:\n"
                  << "  -r, --route <spec>           Define route upstream:\n"
                  << "                               e.g. 'tag:solo=tcp://127.0.0.1:3332'\n"
                  << "                               e.g. 'tag:ocean=unix:///run/bitcoin/ocean.sock'\n"
                  << "                               e.g. 'weight:70=tcp://pool-a.org:3332'\n"
                  << "                               e.g. 'weight:30=tcp://pool-b.org:3332'\n"
                  << "  -l, --listen <uri>           Downstream listen endpoint (default: tcp://0.0.0.0:3332)\n"
                  << "      --target-interval <sec>  Target share submission interval in seconds (default: 10.0)\n"
                  << "      --min-diff <diff>        Minimum vardiff share difficulty (default: 1.0)\n"
                  << "      --max-diff <diff>        Maximum vardiff share difficulty (default: 1e12)\n"
                  << "      --initial-diff <diff>    Initial vardiff difficulty (default: 1.0)\n"
                  << "      --timeout <seconds>      Miner inactivity timeout in seconds (default: 180)\n"
                  << "      --hashrate <H/s>         Nominal hashrate in H/s (0 = auto/relay mode)\n"
                  << "      --user-agent <string>    Custom user agent string for upstream connection\n"
                  << "      --log-level <level>      DEBUG, INFO, WARN, ERROR (default: INFO)\n"
                  << "  -h, --help                   Show this help message\n";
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

                if (parse_common_ini_key(pl.key, pl.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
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
        std::string arg = argv[i];
        if (arg == "-c" || arg == "-conf" || arg == "--conf" || arg == "-config" || arg == "--config") {
            if (i + 1 < argc) ++i;
            continue;
        }
        if (arg.rfind("-conf=", 0) == 0 || arg.rfind("--conf=", 0) == 0 ||
            arg.rfind("-config=", 0) == 0 || arg.rfind("--config=", 0) == 0 ||
            arg.rfind("-c=", 0) == 0) {
            continue;
        }
        if (parse_common_cli_arg(i, argc, argv, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
            continue;
        }
        if ((arg == "-r" || arg == "--route") && i + 1 < argc) {
            if (!cli_routes_set) {
                config.routes.clear();
                cli_routes_set = true;
            }
            config.routes.push_back(parse_splitter_route_spec(argv[++i]));
        } else if (arg.rfind("-r=", 0) == 0 || arg.rfind("--route=", 0) == 0) {
            if (!cli_routes_set) {
                config.routes.clear();
                cli_routes_set = true;
            }
            config.routes.push_back(parse_splitter_route_spec(arg.substr(arg.find('=') + 1)));
        } else if ((arg == "-l" || arg == "--listen") && i + 1 < argc) {
            config.listen_endpoint = Endpoint::parse(argv[++i]);
        } else if (arg.rfind("-l=", 0) == 0 || arg.rfind("--listen=", 0) == 0) {
            config.listen_endpoint = Endpoint::parse(arg.substr(arg.find('=') + 1));
        } else if ((arg == "--log-level" || arg == "-log-level") && i + 1 < argc) {
            config.log_level = parse_log_level(argv[++i]);
        } else if (arg.rfind("--log-level=", 0) == 0 || arg.rfind("-log-level=", 0) == 0) {
            config.log_level = parse_log_level(arg.substr(arg.find('=') + 1));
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
                  << "  -c, -conf, --conf, --config <path>  Path to configuration file\n"
                  << "                                      (default search: ./stratum-pool.conf,\n"
                  << "                                       ~/.stratum-local/stratum-pool.conf,\n"
                  << "                                       /etc/stratum-local/stratum-pool.conf,\n"
                  << "                                       or [pool] in stratum-local.conf)\n\n"
                  << "Options:\n"
                  << "  -u, --upstream <uri>         Upstream Bitcoin node endpoint (default: tcp://127.0.0.1:3332)\n"
                  << "                               e.g. unix:///run/bitcoin/node.sock or tcp://127.0.0.1:8332\n"
                  << "  -l, --listen <uri>           Downstream miner listen endpoint (default: tcp://0.0.0.0:3333)\n"
                  << "      --fee <percent>          Pool fee percentage (e.g. 1.0 for 1%, default: 0.0)\n"
                  << "      --fee-address <addr>     Bitcoin address for pool fee rewards\n"
                  << "      --fallback-address <addr>Bitcoin address for 100% coinbase if window empty\n"
                  << "      --window-diff <diff>     PPLNS window cumulative difficulty capacity (default: 10000.0)\n"
                  << "      --target-interval <sec>  Target share submission interval in seconds (default: 10.0)\n"
                  << "      --min-diff <diff>        Minimum vardiff share difficulty (default: 1.0)\n"
                  << "      --max-diff <diff>        Maximum vardiff share difficulty (default: 1e12)\n"
                  << "      --initial-diff <diff>    Initial vardiff difficulty for undeclared workers (default: 1.0)\n"
                  << "      --timeout <seconds>      Miner inactivity timeout in seconds (default: 180)\n"
                  << "      --hashrate <H/s>         Nominal pool hashrate in H/s (default: 1000000000000)\n"
                  << "      --user-agent <string>    Custom user agent string for upstream connection\n"
                  << "      --log-level <level>      DEBUG, INFO, WARN, ERROR (default: INFO)\n"
                  << "  -h, --help                   Show this help message\n";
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

                if (parse_common_ini_key(pl.key, pl.val, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
                    config.vardiff_min_diff = config.vardiff.min_difficulty;
                    continue;
                }

                if (pl.key == "upstream") {
                    config.upstream_endpoint = Endpoint::parse(pl.val);
                } else if (pl.key == "listen") {
                    config.listen_endpoint = Endpoint::parse(pl.val);
                } else if (pl.key == "fee" || pl.key == "poolfee") {
                    try { config.pplns.pool_fee_percent = std::stod(pl.val); } catch (...) {}
                } else if (pl.key == "feeaddress" || pl.key == "poolfeeaddress") {
                    config.pplns.pool_fee_address = pl.val;
                } else if (pl.key == "fallbackaddress") {
                    config.pplns.fallback_address = pl.val;
                } else if (pl.key == "windowdiff" || pl.key == "windowdifficulty") {
                    try { config.pplns.window_total_difficulty = std::stod(pl.val); } catch (...) {}
                } else if (pl.key == "mindiff" || pl.key == "mindifficulty") {
                    try { config.vardiff.min_difficulty = std::stod(pl.val); } catch (...) {}
                } else if (pl.key == "initialdiff" || pl.key == "initialdifficulty") {
                    try { config.vardiff.initial_difficulty = std::stod(pl.val); } catch (...) {}
                } else if (pl.key == "nominalhashrate" || pl.key == "hashrate") {
                    try { config.nominal_hashrate = std::stoull(pl.val); } catch (...) {}
                } else if (pl.key == "loglevel") {
                    config.log_level = parse_log_level(pl.val);
                }
            }
        }
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-c" || arg == "-conf" || arg == "--conf" || arg == "-config" || arg == "--config") {
            if (i + 1 < argc) ++i;
            continue;
        }
        if (arg.rfind("-conf=", 0) == 0 || arg.rfind("--conf=", 0) == 0 ||
            arg.rfind("-config=", 0) == 0 || arg.rfind("--config=", 0) == 0 ||
            arg.rfind("-c=", 0) == 0) {
            continue;
        }
        if (parse_common_cli_arg(i, argc, argv, config.vardiff, config.inactivity_timeout_seconds, config.nominal_hashrate, config.user_agent)) {
            config.vardiff_min_diff = config.vardiff.min_difficulty;
            continue;
        }
        if ((arg == "-u" || arg == "--upstream") && i + 1 < argc) {
            config.upstream_endpoint = Endpoint::parse(argv[++i]);
        } else if (arg.rfind("-u=", 0) == 0 || arg.rfind("--upstream=", 0) == 0) {
            config.upstream_endpoint = Endpoint::parse(arg.substr(arg.find('=') + 1));
        } else if ((arg == "-l" || arg == "--listen") && i + 1 < argc) {
            config.listen_endpoint = Endpoint::parse(argv[++i]);
        } else if (arg.rfind("-l=", 0) == 0 || arg.rfind("--listen=", 0) == 0) {
            config.listen_endpoint = Endpoint::parse(arg.substr(arg.find('=') + 1));
        } else if (arg == "--fee" && i + 1 < argc) {
            try { config.pplns.pool_fee_percent = std::stod(argv[++i]); } catch (...) {}
        } else if (arg.rfind("--fee=", 0) == 0) {
            try { config.pplns.pool_fee_percent = std::stod(arg.substr(6)); } catch (...) {}
        } else if (arg == "--fee-address" && i + 1 < argc) {
            config.pplns.pool_fee_address = argv[++i];
        } else if (arg.rfind("--fee-address=", 0) == 0) {
            config.pplns.pool_fee_address = arg.substr(14);
        } else if (arg == "--fallback-address" && i + 1 < argc) {
            config.pplns.fallback_address = argv[++i];
        } else if (arg.rfind("--fallback-address=", 0) == 0) {
            config.pplns.fallback_address = arg.substr(19);
        } else if (arg == "--window-diff" && i + 1 < argc) {
            try { config.pplns.window_total_difficulty = std::stod(argv[++i]); } catch (...) {}
        } else if (arg.rfind("--window-diff=", 0) == 0) {
            try { config.pplns.window_total_difficulty = std::stod(arg.substr(14)); } catch (...) {}
        } else if (arg == "--min-diff" && i + 1 < argc) {
            try { config.vardiff.min_difficulty = std::stod(argv[++i]); } catch (...) {}
        } else if (arg.rfind("--min-diff=", 0) == 0) {
            try { config.vardiff.min_difficulty = std::stod(arg.substr(11)); } catch (...) {}
        } else if (arg == "--initial-diff" && i + 1 < argc) {
            try { config.vardiff.initial_difficulty = std::stod(argv[++i]); } catch (...) {}
        } else if (arg.rfind("--initial-diff=", 0) == 0) {
            try { config.vardiff.initial_difficulty = std::stod(arg.substr(15)); } catch (...) {}
        } else if ((arg == "--hashrate" || arg == "--nominal-hashrate") && i + 1 < argc) {
            try { config.nominal_hashrate = std::stoull(argv[++i]); } catch (...) {}
        } else if (arg.rfind("--hashrate=", 0) == 0) {
            try { config.nominal_hashrate = std::stoull(arg.substr(11)); } catch (...) {}
        } else if (arg.rfind("--nominal-hashrate=", 0) == 0) {
            try { config.nominal_hashrate = std::stoull(arg.substr(19)); } catch (...) {}
        } else if ((arg == "--log-level" || arg == "-log-level") && i + 1 < argc) {
            config.log_level = parse_log_level(argv[++i]);
        } else if (arg.rfind("--log-level=", 0) == 0 || arg.rfind("-log-level=", 0) == 0) {
            config.log_level = parse_log_level(arg.substr(arg.find('=') + 1));
        }
    }

    return true;
}

} // namespace stratum_local
