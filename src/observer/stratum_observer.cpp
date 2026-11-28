#include "stratum-local/observer/stratum_observer.h"
#include "stratum-local/message_validator.h"
#include "stratum-local/logging.h"
#include "proto/stratum.capnp.h"

#include <capnp/message.h>
#include <capnp/serialize.h>

namespace stratum_local {

StratumObserver::StratumObserver(kj::AsyncIoContext& context, ObserverConfig config)
    : m_context(context),
      m_config(std::move(config)),
      m_ws_server(m_config.listen_endpoint.port, m_config.accept_shares, m_config.allowed_origins),
      m_tasks(m_task_error_handler) {

    m_ws_server.setStatsProvider([this]() -> ServerTelemetryStats {
        ServerTelemetryStats stats;
        stats.active_ws_clients = m_ws_server.activeClientCount();
        stats.active_capnp_clients = m_ws_server.activeCapnpClientCount();
        stats.active_json_clients = m_ws_server.activeJsonClientCount();
        stats.active_miners = stats.active_ws_clients;
        stats.tip_height = m_tip_height.load(std::memory_order_relaxed);
        stats.total_shares_accepted = m_total_shares_accepted.load(std::memory_order_relaxed);
        stats.total_shares_rejected = m_total_shares_rejected.load(std::memory_order_relaxed);
        return stats;
    });
}

StratumObserver::~StratumObserver() {
    stop();
}

void StratumObserver::stop() {
    if (!m_running.exchange(false)) {
        return;
    }
    m_tasks.clear();
    m_stream = nullptr;
    m_stream_holder = nullptr;
    m_http_server.reset();
    m_http_receiver = nullptr;
}

kj::Promise<void> StratumObserver::start() {
    auto& timer = m_context.provider->getTimer();
    m_http_server = std::make_unique<kj::HttpServer>(
        timer, m_ws_server.getHeaderTable(), m_ws_server);

    return m_config.listen_endpoint.listen(m_context)
        .then([this](kj::Own<kj::ConnectionReceiver> receiver) {
            m_http_receiver = kj::mv(receiver);
            SL_LOG_INFO("[NET] Listening: peer=" << m_config.listen_endpoint.to_string()
                        << " role=http/ws");
            m_tasks.add(m_http_server->listenHttp(*m_http_receiver));
            m_tasks.add(connectAndRun());
            m_tasks.add(broadcastTickLoop());
        });
}

kj::Promise<void> StratumObserver::broadcastTickLoop() {
    if (!m_running.load()) {
        return kj::READY_NOW;
    }
    return m_context.provider->getTimer()
        .afterDelay(50 * kj::MILLISECONDS)
        .then([this]() -> kj::Promise<void> {
            if (!m_running.load()) {
                return kj::READY_NOW;
            }
            m_ws_server.processPendingBroadcasts();
            return broadcastTickLoop();
        });
}

kj::Promise<void> StratumObserver::connectAndRun() {
    if (!m_running.load()) {
        return kj::READY_NOW;
    }

    SL_LOG_INFO("[UPSTREAM] Connecting: peer=" << m_config.upstream_endpoint.to_string());

    return m_config.upstream_endpoint.connect(m_context)
        .then([this](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            m_stream = stream.get();
            m_stream_holder = kj::mv(stream);

            UpstreamRegistrationConfig reg_cfg;
            reg_cfg.user_identity = !m_config.identity.empty() ? m_config.identity : "sl-observer";
            reg_cfg.nominal_hashrate = 0;
            reg_cfg.user_agent = "sl-observer/0.1.0";
            reg_cfg.expected_magic = m_config.magic;

            return performUpstreamRegistration(*m_stream, m_config.upstream_endpoint.to_string(), reg_cfg)
                .then([this](UpstreamSessionInfo info) {
                    m_server_identity = std::move(info.server_identity);
                    m_server_agent = std::move(info.server_agent);
                    m_session_extranonce = std::move(info.session_extranonce);
                    m_ws_server.setServerIdentity(m_server_identity);
                    m_ws_server.setServerAgent(m_server_agent);
                    m_ws_server.setNetworkMagic(info.network_magic);
                });
        })
        .then([this]() -> kj::Promise<void> {
            return readLoop();
        })
        .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
            m_stream = nullptr;
            m_stream_holder = nullptr;
            if (!m_running.load()) {
                return kj::READY_NOW;
            }
            SL_LOG_WARN("[UPSTREAM] " << m_config.upstream_endpoint.to_string()
                        << " connection failed: "
                        << sanitize_log_field(e.getDescription().cStr(), 512)
                        << ". Retrying in 2s...");
            return m_context.provider->getTimer()
                .afterDelay(2 * kj::SECONDS)
                .then([this]() { return connectAndRun(); });
        });
}

kj::Promise<void> StratumObserver::readLoop() {
    if (!m_running.load() || m_stream == nullptr) {
        return kj::READY_NOW;
    }

    return readFrame(*m_stream).then([this](kj::Array<capnp::word> words) mutable -> kj::Promise<void> {
        auto bytes = words.asBytes();
        std::vector<uint8_t> frame_bytes(bytes.begin(), bytes.end());

        capnp::FlatArrayMessageReader reader(words);
        stratum::capnp::StratumMessage::Reader msg;
        std::string err;
        if (!MessageValidator::validateReader(reader, msg, err)) {
            SL_LOG_ERROR("[UPSTREAM] Invalid message, closing connection: " << err);
            return KJ_EXCEPTION(DISCONNECTED, "Invalid upstream message: " + err);
        }

        if (msg.isMiningJob()) {
            auto job = msg.getMiningJob();
            m_tip_height.store(job.getHeight(), std::memory_order_relaxed);
            SL_LOG_INFO("[JOB] Received: height=" << job.getHeight()
                        << " id=" << job.getJobId()
                        << " reward=" << job.getTotalSats() << " sats");

            auto frame_shared = makeJobBuffer(std::move(frame_bytes));
            m_ws_server.setCurrentJob(frame_shared);
            m_ws_server.queueBroadcast(std::move(frame_shared));
            m_ws_server.processPendingBroadcasts();
        } else if (msg.isSetTarget()) {
            SL_LOG_DEBUG("[UPSTREAM] Received SetTarget");
        }

        return readLoop();
    });
}

} // namespace stratum_local
