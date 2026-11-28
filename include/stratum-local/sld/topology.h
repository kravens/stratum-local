#pragma once

#include "stratum-local/config.h"

#include <string>
#include <vector>

namespace stratum_local {

enum class ComponentKind {
    SERVER,
    ROUTER,
    POOL,
    TAG,
    SV1_LISTENER,
    SV1_UPSTREAM,
    OBSERVER,
};

const char* component_kind_name(ComponentKind kind);

struct TopologyNode {
    std::string id;       // Canonical ID, e.g. "server.node1", "router", "pool.friends"
    std::string instance; // Optional instance suffix after '.' (empty for singleton)
    ComponentKind kind{ComponentKind::SERVER};
    std::vector<std::string> inproc_deps; // Canonical IDs of upstream components wired via inproc://

    ServerConfig server;
    RouterConfig router;
    PoolConfig pool;
    TagConfig tag;
    Sv1DownstreamConfig sv1_listener;
    Sv1UpstreamConfig sv1_upstream;
    ObserverConfig observer;
};

struct TopologyConfig {
    std::string config_file_path;
    LogLevel log_level{LogLevel::INFO};
    bool log_level_set{false};
    bool check_only{false};
    bool reset_state{false};
    std::vector<TopologyNode> nodes; // Topologically ordered: upstreams before downstreams
};

// Load and validate a multi-component topology from an INI file path.
bool load_topology_file(const std::string& file_path, TopologyConfig& out_config, std::string& err_msg);

// Load and validate a topology from CLI arguments (`sld [options] [config_path]`).
// Returns false with err_msg == "help" when --help / -h is requested.
bool load_sld_config(int argc, char* argv[], TopologyConfig& out_config, std::string& err_msg);

} // namespace stratum_local
