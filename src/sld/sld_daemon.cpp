#include "stratum-local/sld/sld_daemon.h"
#include "stratum-local/logging.h"

#include <sstream>

namespace stratum_local {

void SldDaemon::RunningComponent::stop() {
    if (observer) observer->stop();
    if (sv1_listener) sv1_listener->stop();
    if (tag) tag->stop();
    if (pool) pool->stop();
    if (router) router->stop();
    if (sv1_upstream) sv1_upstream->stop();
    if (server) server->stop();
}

void SldDaemon::logTopologySummary(const TopologyConfig& config) {
    SL_LOG_STARTUP("sld: Stratum Local Unified Topology Daemon");
    if (!config.config_file_path.empty()) {
        SL_LOG_STARTUP("  config    : " << config.config_file_path);
    }
    SL_LOG_STARTUP("  log level : " << log_level_to_string(config.log_level));
    SL_LOG_STARTUP("  components: " << config.nodes.size() << " (startup order)");

    for (size_t i = 0; i < config.nodes.size(); ++i) {
        const auto& node = config.nodes[i];
        std::ostringstream line;
        line << "  [" << (i + 1) << "] " << node.id << " (" << component_kind_name(node.kind) << ")";

        auto append_list = [&](const char* label, const std::vector<Endpoint>& eps) {
            if (eps.empty()) return;
            line << " " << label << "=";
            for (size_t k = 0; k < eps.size(); ++k) {
                if (k > 0) line << ",";
                line << eps[k].to_string();
            }
        };

        switch (node.kind) {
            case ComponentKind::SERVER:
                line << " ipc=" << node.server.socket_path;
                append_list("listen", node.server.listen_endpoints);
                break;
            case ComponentKind::ROUTER: {
                line << " mode=" << router_mode_name(node.router.mode) << " upstream=";
                for (size_t k = 0; k < node.router.upstreams.size(); ++k) {
                    if (k > 0) line << ",";
                    line << node.router.upstreams[k].endpoint.to_string();
                    if (node.router.mode == RouterMode::WEIGHTED) {
                        line << "(w=" << node.router.upstreams[k].weight << ")";
                    }
                }
                append_list("listen", node.router.listen_endpoints);
                break;
            }
            case ComponentKind::POOL: {
                line << " upstream=" << node.pool.upstream_endpoint.to_string()
                     << " listen=" << node.pool.listen_endpoint.to_string();
                for (const auto& ex : node.pool.extra_listen_endpoints) {
                    line << "," << ex.to_string();
                }
                line << " mode=" << accounting_mode_to_string(node.pool.pplns.mode);
                break;
            }
            case ComponentKind::TAG: {
                line << " upstream=" << node.tag.upstream_endpoint.to_string()
                     << " listen=" << node.tag.listen_endpoint.to_string();
                for (const auto& ex : node.tag.extra_listen_endpoints) {
                    line << "," << ex.to_string();
                }
                break;
            }
            case ComponentKind::SV1_LISTENER:
                line << " upstream=" << node.sv1_listener.effective_upstream_endpoint().to_string()
                     << " listen=" << node.sv1_listener.listen_endpoint.to_string();
                break;
            case ComponentKind::SV1_UPSTREAM: {
                line << " upstream=" << node.sv1_upstream.effective_upstream_endpoint().to_string()
                     << " listen=" << node.sv1_upstream.listen_endpoint.to_string();
                for (const auto& ex : node.sv1_upstream.extra_listen_endpoints) {
                    line << "," << ex.to_string();
                }
                break;
            }
            case ComponentKind::OBSERVER:
                line << " upstream=" << node.observer.upstream_endpoint.to_string()
                     << " listen=" << node.observer.listen_endpoint.to_string();
                break;
        }
        SL_LOG_STARTUP(line.str());
    }
}

SldDaemon::SldDaemon(kj::AsyncIoContext& context, TopologyConfig config)
    : m_context(context),
      m_config(std::move(config)),
      m_tasks(m_task_error_handler) {}

SldDaemon::~SldDaemon() {
    stop();
}

bool SldDaemon::prepare(std::string& err_msg) {
    for (const auto& node : m_config.nodes) {
        if (node.kind == ComponentKind::POOL) {
            if (!gate_state_file(node.pool)) {
                err_msg = "[" + node.id + "] state file gate failed";
                return false;
            }
        }
    }
    return true;
}

kj::Promise<void> SldDaemon::start() {
    if (m_running.exchange(true)) {
        return kj::READY_NOW;
    }

    m_components.clear();
    m_components.reserve(m_config.nodes.size());

    for (const auto& node : m_config.nodes) {
        RunningComponent comp;
        comp.id = node.id;
        comp.kind = node.kind;

        SL_LOG_INFO("[SLD] Starting component [" << node.id << "] (" << component_kind_name(node.kind) << ")");

        switch (node.kind) {
            case ComponentKind::SERVER:
                comp.server = std::make_unique<StratumServerDaemon>(
                    m_context, node.server, /*use_host_io_context=*/true);
                m_tasks.add(comp.server->start());
                break;
            case ComponentKind::ROUTER:
                comp.router = std::make_unique<StratumRouter>(m_context, node.router);
                m_tasks.add(comp.router->start());
                break;
            case ComponentKind::POOL:
                comp.pool = std::make_unique<StratumPool>(m_context, node.pool);
                m_tasks.add(comp.pool->start());
                break;
            case ComponentKind::TAG:
                comp.tag = std::make_unique<StratumTag>(m_context, node.tag);
                m_tasks.add(comp.tag->start());
                break;
            case ComponentKind::SV1_LISTENER:
                comp.sv1_listener = std::make_unique<Sv1DownstreamGateway>(m_context, node.sv1_listener);
                m_tasks.add(comp.sv1_listener->start());
                break;
            case ComponentKind::SV1_UPSTREAM:
                comp.sv1_upstream = std::make_unique<Sv1UpstreamBridge>(m_context, node.sv1_upstream);
                m_tasks.add(comp.sv1_upstream->start());
                break;
            case ComponentKind::OBSERVER:
                comp.observer = std::make_unique<StratumObserver>(m_context, node.observer);
                m_tasks.add(comp.observer->start());
                break;
        }

        m_components.push_back(std::move(comp));
    }

    return kj::READY_NOW;
}

void SldDaemon::stop() {
    if (!m_running.exchange(false)) {
        return;
    }

    m_tasks.clear();

    // Stop components in reverse topological order (downstreams before upstreams).
    for (auto it = m_components.rbegin(); it != m_components.rend(); ++it) {
        SL_LOG_INFO("[SLD] Stopping component [" << it->id << "]");
        it->stop();
    }
    m_components.clear();
}

} // namespace stratum_local
