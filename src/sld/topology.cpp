#include "stratum-local/sld/topology.h"
#include "stratum-local/config_parser.h"
#include "stratum-local/logging.h"

#include <algorithm>
#include <cctype>
#include <deque>
#include <iostream>
#include <map>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace stratum_local {

const char* component_kind_name(ComponentKind kind) {
    switch (kind) {
        case ComponentKind::SERVER: return "server";
        case ComponentKind::ROUTER: return "router";
        case ComponentKind::POOL: return "pool";
        case ComponentKind::TAG: return "tag";
        case ComponentKind::SV1_LISTENER: return "sv1-listener";
        case ComponentKind::SV1_UPSTREAM: return "sv1-upstream";
        case ComponentKind::OBSERVER: return "observer";
    }
    return "unknown";
}

namespace {

bool parse_component_kind(const std::string& raw_type, ComponentKind& out_kind) {
    std::string norm = normalize_key(raw_type);
    if (norm == "server" || norm == "slserver") {
        out_kind = ComponentKind::SERVER;
        return true;
    }
    if (norm == "router" || norm == "slrouter") {
        out_kind = ComponentKind::ROUTER;
        return true;
    }
    if (norm == "pool" || norm == "slpool") {
        out_kind = ComponentKind::POOL;
        return true;
    }
    if (norm == "tag" || norm == "sltag") {
        out_kind = ComponentKind::TAG;
        return true;
    }
    if (norm == "sv1listener" || norm == "slsv1listener" || norm == "sv1downstream") {
        out_kind = ComponentKind::SV1_LISTENER;
        return true;
    }
    if (norm == "sv1upstream" || norm == "slsv1upstream") {
        out_kind = ComponentKind::SV1_UPSTREAM;
        return true;
    }
    if (norm == "observer" || norm == "slobserver") {
        out_kind = ComponentKind::OBSERVER;
        return true;
    }
    return false;
}

bool kind_accepts_sl_downstream(ComponentKind kind) {
    switch (kind) {
        case ComponentKind::SERVER:
        case ComponentKind::ROUTER:
        case ComponentKind::POOL:
        case ComponentKind::TAG:
        case ComponentKind::SV1_UPSTREAM:
            return true;
        case ComponentKind::SV1_LISTENER:
        case ComponentKind::OBSERVER:
            return false;
    }
    return false;
}

std::string normalize_section_id_token(const std::string& raw) {
    std::string trimmed = trim(raw);
    if (trimmed.empty()) return "";
    size_t dot = trimmed.find('.');
    if (dot == std::string::npos) {
        ComponentKind k;
        if (parse_component_kind(trimmed, k)) {
            return component_kind_name(k);
        }
        return normalize_key(trimmed);
    }
    std::string left = trimmed.substr(0, dot);
    std::string right = trimmed.substr(dot + 1);
    ComponentKind k;
    std::string norm_left = parse_component_kind(left, k) ? component_kind_name(k) : normalize_key(left);
    return norm_left + "." + normalize_key(right);
}

bool is_global_section(const std::string& sec) {
    return sec.empty() || sec == "common" || sec == "global" || sec == "sld";
}

bool is_inheritable_global_key(const std::string& key) {
    return key == "magic" || key == "networkmagic" ||
           key == "loglevel" || key == "debug" || key == "v" || key == "verbose" ||
           key == "q" || key == "quiet" || key == "trace" ||
           key == "inactivitytimeout" || key == "timeout" ||
           key == "allownonstandardpayouts";
}

struct RawSection {
    std::string id;
    std::string instance;
    ComponentKind kind;
    std::vector<ConfigEntry> entries;
    bool referenced_inproc{false};
    std::vector<std::string> inproc_deps;
};

// Resolves a symbolic upstream reference (e.g. "server.node1", "node1", "inproc://server.node1")
// against the declared topology components.
// Returns:
//   1 if resolved to a topology component (sets out_target_id),
//   0 if not a symbolic reference (normal URI/host:port),
//  -1 on error (ambiguous name or non-Stratum-Local target, sets err_msg).
int resolve_symbolic_upstream(
    const std::string& token,
    const std::unordered_map<std::string, size_t>& id_to_idx,
    const std::unordered_map<std::string, std::vector<size_t>>& short_to_idxs,
    const std::vector<RawSection>& sections,
    std::string& out_target_id,
    std::string& err_msg) {

    std::string candidate = token;
    bool explicit_inproc = false;
    if (candidate.rfind("inproc://", 0) == 0) {
        candidate = candidate.substr(9);
        explicit_inproc = true;
    } else if (candidate.find("://") != std::string::npos ||
               candidate.find(':') != std::string::npos ||
               candidate.find('/') != std::string::npos ||
               (!candidate.empty() && candidate.front() == '@')) {
        return 0;
    }

    std::string norm_full = normalize_section_id_token(candidate);
    auto it = id_to_idx.find(norm_full);
    size_t target_idx = 0;
    bool found = false;

    if (it != id_to_idx.end()) {
        target_idx = it->second;
        found = true;
    } else if (candidate.find('.') == std::string::npos) {
        std::string norm_short = normalize_key(candidate);
        auto sit = short_to_idxs.find(norm_short);
        if (sit != short_to_idxs.end()) {
            if (sit->second.size() > 1) {
                err_msg = "ambiguous upstream component reference '" + token +
                          "'; qualify with type prefix (e.g. " +
                          sections[sit->second[0]].id + " or " + sections[sit->second[1]].id + ")";
                return -1;
            }
            target_idx = sit->second[0];
            found = true;
        }
    }

    if (!found) {
        if (explicit_inproc) {
            err_msg = "inproc upstream '" + token + "' does not match any component in this topology";
            return -1;
        }
        return 0;
    }

    const auto& target = sections[target_idx];
    if (!kind_accepts_sl_downstream(target.kind)) {
        err_msg = "component '" + target.id + "' (" + component_kind_name(target.kind) +
                  ") cannot be used as a Stratum Local upstream";
        return -1;
    }

    out_target_id = target.id;
    return 1;
}

static constexpr const char* SLD_HELP_TEXT =
    "Usage: sld [options] [config_path]\n\n"
    "Stratum Local Unified Topology Daemon\n"
    "Hosts a complete multi-component Stratum Local topology inside a single process,\n"
    "connecting internal hops over zero-socket KJ in-memory pipes (inproc://).\n\n"
    "Configuration File (INI with named instances):\n"
    "  -c, -conf, --config <path>   Path to topology configuration file\n"
    "                               (default search: ./sld.conf, ~/.sl/sld.conf,\n"
    "                                /etc/sl/sld.conf, /etc/sld.conf)\n\n"
    "Supported Component Sections:\n"
    "  [global]                     Shared defaults (magic, loglevel, timeout, etc.)\n"
    "  [server] / [server.<name>]   Bitcoin Core IPC mining server\n"
    "  [router] / [router.<name>]   Multi-upstream failover / reward / weighted router\n"
    "  [pool] / [pool.<name>]       Accountless on-chain PPLNS micro-pool\n"
    "  [tag] / [tag.<name>]         Coinbase OP_RETURN injector\n"
    "  [sv1-listener[.<name>]]      Legacy SV1 ASIC downstream listener\n"
    "  [sv1-upstream[.<name>]]      Legacy SV1 upstream pool bridge\n"
    "  [observer] / [observer.<name>] HTTP/WebSocket observability gateway\n\n"
    "Options:\n"
    "  --check                      Validate topology config, print resolved wiring, and exit\n"
    "  --reset-state                Pass reset-state to all configured pool instances\n"
    "  --loglevel <level>           Override global log level: trace, debug, info, warn, error\n"
    "  -v, --verbose                Verbose logging (alias for --loglevel debug)\n"
    "  -q, --quiet                  Quiet logging (alias for --loglevel warn)\n"
    "  -h, --help                   Display this help message\n";

} // anonymous namespace

bool load_topology_file(const std::string& file_path, TopologyConfig& out_config, std::string& err_msg) {
    std::vector<ConfigEntry> raw_entries;
    if (!parse_ini_file(file_path, raw_entries, err_msg)) {
        return false;
    }

    out_config.config_file_path = file_path;
    out_config.nodes.clear();

    std::vector<ConfigEntry> global_entries;
    std::vector<RawSection> sections;
    std::unordered_map<std::string, size_t> id_to_idx;
    std::unordered_map<std::string, std::vector<size_t>> short_to_idxs;

    for (const auto& entry : raw_entries) {
        if (is_global_section(entry.section)) {
            if (entry.key == "loglevel") {
                if (!out_config.log_level_set) {
                    out_config.log_level = parse_log_level(entry.val, out_config.log_level);
                }
            } else if (entry.key == "debug" || entry.key == "v" || entry.key == "verbose") {
                bool b = true;
                if (!parse_bool_val(entry.val, b) || b) {
                    if (!out_config.log_level_set) out_config.log_level = LogLevel::DEBUG;
                }
            } else if (entry.key == "q" || entry.key == "quiet") {
                if (!out_config.log_level_set) out_config.log_level = LogLevel::WARN;
            } else if (entry.key == "trace") {
                if (!out_config.log_level_set) out_config.log_level = LogLevel::TRACE;
            }
            if (is_inheritable_global_key(entry.key)) {
                ConfigEntry g = entry;
                g.section = "common";
                global_entries.push_back(std::move(g));
            }
            continue;
        }

        // Parse section header: "<type>" or "<type>.<instance>"
        size_t dot = entry.section.find('.');
        std::string raw_type = (dot == std::string::npos) ? entry.section : entry.section.substr(0, dot);
        std::string raw_inst = (dot == std::string::npos) ? "" : entry.section.substr(dot + 1);

        ComponentKind kind;
        if (!parse_component_kind(raw_type, kind)) {
            err_msg = "line " + std::to_string(entry.lineno) + ": unknown sld component section [" + entry.section + "]";
            return false;
        }
        if (dot != std::string::npos && raw_inst.empty()) {
            err_msg = "line " + std::to_string(entry.lineno) + ": empty instance name in section [" + entry.section + "]";
            return false;
        }

        std::string canon_id = raw_inst.empty()
            ? std::string(component_kind_name(kind))
            : (std::string(component_kind_name(kind)) + "." + raw_inst);

        auto it = id_to_idx.find(canon_id);
        size_t sec_idx = 0;
        if (it == id_to_idx.end()) {
            sec_idx = sections.size();
            id_to_idx[canon_id] = sec_idx;
            if (!raw_inst.empty()) {
                short_to_idxs[raw_inst].push_back(sec_idx);
            }
            RawSection rs;
            rs.id = canon_id;
            rs.instance = raw_inst;
            rs.kind = kind;
            sections.push_back(std::move(rs));
        } else {
            sec_idx = it->second;
        }

        ConfigEntry local = entry;
        local.section.clear();
        sections[sec_idx].entries.push_back(std::move(local));
    }

    if (sections.empty()) {
        err_msg = "topology config '" + file_path + "' defines no components";
        return false;
    }

    // Pass 2: Resolve symbolic upstream references into inproc://<target_id>
    for (auto& sec : sections) {
        for (auto& entry : sec.entries) {
            if (entry.key != "upstream" && entry.key != "u") {
                continue;
            }
            if (sec.kind == ComponentKind::SERVER || sec.kind == ComponentKind::SV1_UPSTREAM) {
                continue;
            }

            if (sec.kind == ComponentKind::ROUTER) {
                std::istringstream iss(entry.val);
                std::string first_token;
                if (!(iss >> first_token)) {
                    continue;
                }
                std::string rest;
                std::getline(iss, rest);
                std::string target_id;
                int rc = resolve_symbolic_upstream(
                    first_token, id_to_idx, short_to_idxs, sections, target_id, err_msg);
                if (rc < 0) {
                    err_msg = "[" + sec.id + "] line " + std::to_string(entry.lineno) + ": " + err_msg;
                    return false;
                }
                if (rc == 1) {
                    if (target_id == sec.id) {
                        err_msg = "[" + sec.id + "] cannot reference itself as upstream";
                        return false;
                    }
                    entry.val = "inproc://" + target_id + rest;
                    sections[id_to_idx[target_id]].referenced_inproc = true;
                    if (std::find(sec.inproc_deps.begin(), sec.inproc_deps.end(), target_id) == sec.inproc_deps.end()) {
                        sec.inproc_deps.push_back(target_id);
                    }
                }
            } else {
                std::string token = trim(entry.val);
                std::string target_id;
                int rc = resolve_symbolic_upstream(
                    token, id_to_idx, short_to_idxs, sections, target_id, err_msg);
                if (rc < 0) {
                    err_msg = "[" + sec.id + "] line " + std::to_string(entry.lineno) + ": " + err_msg;
                    return false;
                }
                if (rc == 1) {
                    if (target_id == sec.id) {
                        err_msg = "[" + sec.id + "] cannot reference itself as upstream";
                        return false;
                    }
                    entry.val = "inproc://" + target_id;
                    sections[id_to_idx[target_id]].referenced_inproc = true;
                    if (std::find(sec.inproc_deps.begin(), sec.inproc_deps.end(), target_id) == sec.inproc_deps.end()) {
                        sec.inproc_deps.push_back(target_id);
                    }
                }
            }
        }
    }

    // Pass 3: Parse per-component configs using existing config.cpp handlers
    std::vector<TopologyNode> built_nodes;
    built_nodes.reserve(sections.size());

    for (const auto& sec : sections) {
        TopologyNode node;
        node.id = sec.id;
        node.instance = sec.instance;
        node.kind = sec.kind;
        node.inproc_deps = sec.inproc_deps;

        std::vector<ConfigEntry> combined;
        combined.reserve(global_entries.size() + sec.entries.size());
        combined.insert(combined.end(), global_entries.begin(), global_entries.end());
        combined.insert(combined.end(), sec.entries.begin(), sec.entries.end());

        bool has_explicit_identity = false;
        for (const auto& e : sec.entries) {
            if (e.key == "identity" || e.key == "serveridentity") {
                has_explicit_identity = true;
                break;
            }
        }

        const Endpoint inproc_ep = Endpoint::parse("inproc://" + sec.id);
        std::string comp_err;
        bool ok = false;

        switch (sec.kind) {
            case ComponentKind::SERVER: {
                ok = apply_server_config_entries(combined, node.server, comp_err);
                if (ok) {
                    if (!has_explicit_identity) node.server.identity = sec.id;
                    if (sec.referenced_inproc) {
                        if (!node.server.listen_configured) {
                            node.server.listen_endpoints = {inproc_ep};
                        } else {
                            node.server.listen_endpoints.push_back(inproc_ep);
                        }
                    }
                }
                break;
            }
            case ComponentKind::ROUTER: {
                ok = apply_router_config_entries(combined, node.router, comp_err);
                if (ok) {
                    if (!has_explicit_identity) node.router.identity = sec.id;
                    if (sec.referenced_inproc) {
                        if (!node.router.listen_set) {
                            node.router.listen_endpoints = {inproc_ep};
                            node.router.listen_set = true;
                        } else {
                            node.router.listen_endpoints.push_back(inproc_ep);
                        }
                    }
                    if (!node.router.listen_set) {
                        comp_err = "router requires a listen endpoint (or a downstream component referencing it)";
                        ok = false;
                    } else if (node.router.upstreams.empty()) {
                        comp_err = "router requires at least one upstream";
                        ok = false;
                    }
                }
                break;
            }
            case ComponentKind::POOL: {
                ok = apply_pool_config_entries(combined, node.pool, comp_err);
                if (ok) {
                    if (!has_explicit_identity) node.pool.identity = sec.id;
                    if (out_config.reset_state) node.pool.reset_state = true;
                    if (sec.referenced_inproc) {
                        if (!node.pool.listen_set) {
                            node.pool.listen_endpoint = inproc_ep;
                            node.pool.listen_set = true;
                        } else {
                            node.pool.extra_listen_endpoints.push_back(inproc_ep);
                        }
                    }
                    if (!node.pool.listen_set) {
                        comp_err = "pool requires a listen endpoint (or a downstream component referencing it)";
                        ok = false;
                    } else if (!node.pool.upstream_set) {
                        comp_err = "pool requires an upstream endpoint";
                        ok = false;
                    }
                }
                break;
            }
            case ComponentKind::TAG: {
                ok = apply_tag_config_entries(combined, node.tag, comp_err);
                if (ok) {
                    if (!has_explicit_identity) node.tag.identity = sec.id;
                    if (sec.referenced_inproc) {
                        if (!node.tag.listen_set) {
                            node.tag.listen_endpoint = inproc_ep;
                            node.tag.listen_set = true;
                        } else {
                            node.tag.extra_listen_endpoints.push_back(inproc_ep);
                        }
                    }
                    if (!node.tag.listen_set) {
                        comp_err = "tag requires a listen endpoint (or a downstream component referencing it)";
                        ok = false;
                    } else if (!node.tag.upstream_set) {
                        comp_err = "tag requires an upstream endpoint";
                        ok = false;
                    }
                }
                break;
            }
            case ComponentKind::SV1_LISTENER: {
                ok = apply_sv1_listener_config_entries(combined, node.sv1_listener, comp_err);
                if (ok) {
                    if (!has_explicit_identity) node.sv1_listener.identity = sec.id;
                    if (!node.sv1_listener.upstream_set) {
                        comp_err = "sv1-listener requires an upstream endpoint";
                        ok = false;
                    }
                }
                break;
            }
            case ComponentKind::SV1_UPSTREAM: {
                ok = apply_sv1_upstream_config_entries(combined, node.sv1_upstream, comp_err);
                if (ok) {
                    if (!has_explicit_identity) node.sv1_upstream.identity = sec.id;
                    if (sec.referenced_inproc) {
                        if (!node.sv1_upstream.listen_set) {
                            node.sv1_upstream.listen_endpoint = inproc_ep;
                            node.sv1_upstream.listen_set = true;
                        } else {
                            node.sv1_upstream.extra_listen_endpoints.push_back(inproc_ep);
                        }
                    }
                    if (!node.sv1_upstream.listen_set) {
                        comp_err = "sv1-upstream requires a listen endpoint (or a downstream component referencing it)";
                        ok = false;
                    }
                }
                break;
            }
            case ComponentKind::OBSERVER: {
                ok = apply_observer_config_entries(combined, node.observer, comp_err);
                if (ok) {
                    if (!has_explicit_identity) node.observer.identity = sec.id;
                    if (!node.observer.upstream_set) {
                        comp_err = "observer requires an upstream endpoint";
                        ok = false;
                    }
                }
                break;
            }
        }

        if (!ok) {
            err_msg = "[" + sec.id + "] " + comp_err;
            return false;
        }

        built_nodes.push_back(std::move(node));
    }

    // Pass 4: Topological sort (Kahn's algorithm) so upstreams start before downstreams.
    const size_t n = built_nodes.size();
    std::vector<size_t> indegree(n, 0);
    std::vector<std::vector<size_t>> dependents(n);
    for (size_t i = 0; i < n; ++i) {
        for (const auto& dep_id : built_nodes[i].inproc_deps) {
            size_t dep_idx = id_to_idx[dep_id];
            dependents[dep_idx].push_back(i);
            indegree[i]++;
        }
    }

    std::deque<size_t> ready;
    for (size_t i = 0; i < n; ++i) {
        if (indegree[i] == 0) {
            ready.push_back(i);
        }
    }

    std::vector<size_t> order;
    order.reserve(n);
    while (!ready.empty()) {
        size_t u = ready.front();
        ready.pop_front();
        order.push_back(u);
        for (size_t v : dependents[u]) {
            if (--indegree[v] == 0) {
                ready.push_back(v);
            }
        }
    }

    if (order.size() != n) {
        std::ostringstream cycle_list;
        bool first = true;
        for (size_t i = 0; i < n; ++i) {
            if (indegree[i] > 0) {
                if (!first) cycle_list << ", ";
                cycle_list << built_nodes[i].id;
                first = false;
            }
        }
        err_msg = "cyclic upstream dependency detected among components: " + cycle_list.str();
        return false;
    }

    out_config.nodes.reserve(n);
    for (size_t idx : order) {
        out_config.nodes.push_back(std::move(built_nodes[idx]));
    }
    return true;
}

bool load_sld_config(int argc, char* argv[], TopologyConfig& out_config, std::string& err_msg) {
    std::string explicit_conf;
    bool help_requested = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help" || arg == "-help") {
            help_requested = true;
            break;
        }
        if (arg == "--check" || arg == "-check") {
            out_config.check_only = true;
            continue;
        }
        if (arg == "--reset-state" || arg == "-reset-state") {
            out_config.reset_state = true;
            continue;
        }
        if (arg == "-v" || arg == "--verbose" || arg == "--debug") {
            out_config.log_level = LogLevel::DEBUG;
            out_config.log_level_set = true;
            continue;
        }
        if (arg == "-q" || arg == "--quiet") {
            out_config.log_level = LogLevel::WARN;
            out_config.log_level_set = true;
            continue;
        }
        if (arg == "--trace") {
            out_config.log_level = LogLevel::TRACE;
            out_config.log_level_set = true;
            continue;
        }
        if (arg == "-c" || arg == "-conf" || arg == "--conf" || arg == "--config") {
            if (i + 1 >= argc) {
                err_msg = "missing argument for " + arg;
                return false;
            }
            explicit_conf = argv[++i];
            continue;
        }
        if (arg.rfind("--config=", 0) == 0) {
            explicit_conf = arg.substr(9);
            continue;
        }
        if (arg.rfind("--conf=", 0) == 0) {
            explicit_conf = arg.substr(7);
            continue;
        }
        if (arg.rfind("-conf=", 0) == 0) {
            explicit_conf = arg.substr(6);
            continue;
        }
        if (arg == "--loglevel" || arg == "--log-level") {
            if (i + 1 >= argc) {
                err_msg = "missing argument for " + arg;
                return false;
            }
            out_config.log_level = parse_log_level(argv[++i], out_config.log_level);
            out_config.log_level_set = true;
            continue;
        }
        if (arg.rfind("--loglevel=", 0) == 0 || arg.rfind("--log-level=", 0) == 0) {
            size_t eq = arg.find('=');
            std::string val = arg.substr(eq + 1);
            out_config.log_level = parse_log_level(val, out_config.log_level);
            out_config.log_level_set = true;
            continue;
        }
        if (!arg.empty() && arg[0] != '-' && explicit_conf.empty()) {
            explicit_conf = arg;
            continue;
        }
        err_msg = "unknown argument: " + arg;
        return false;
    }

    if (help_requested) {
        std::cout << SLD_HELP_TEXT;
        err_msg = "help";
        return false;
    }

    bool is_explicit = false;
    std::string conf_path = find_config_path("sld.conf", explicit_conf, is_explicit);
    if (conf_path.empty()) {
        err_msg = "no sld topology config found (pass --config <path> or create ./sld.conf)";
        return false;
    }

    return load_topology_file(conf_path, out_config, err_msg);
}

} // namespace stratum_local
