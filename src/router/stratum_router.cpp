#include "stratum-local/stratum_router.h"
#include "stratum-local/common.h"
#include "stratum-local/message_validator.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace stratum_local {

namespace {
constexpr size_t kMaxVirtualJobsPerUpstream = 64;
constexpr size_t kNoUpstream = std::numeric_limits<size_t>::max();
} // namespace

StratumRouter::StratumRouter(kj::AsyncIoContext& context, RouterConfig config)
    : m_context(context),
      m_config(std::move(config)) {

    for (size_t i = 0; i < m_config.upstreams.size(); ++i) {
        auto upstream = std::make_unique<UpstreamState>();
        upstream->index = i;
        upstream->config = m_config.upstreams[i];
        upstream->upstream_target = target_from_difficulty(1.0);
        m_upstreams.push_back(std::move(upstream));
    }
    m_virtual_job_history.resize(m_upstreams.size());
    m_weight_credits.assign(m_upstreams.size(), 0.0);

    m_downstream_server = std::make_unique<StratumTcpServer>(m_config.listen_endpoint.port);
    init_stratum_server(*m_downstream_server, {
        .server_identity = m_config.identity,
        .server_agent = m_config.server_agent,
        .magic = m_config.magic,
        .inactivity_timeout_seconds = m_config.inactivity_timeout_seconds,
        .vardiff = std::make_shared<VardiffEngine>(m_config.vardiff),
        .timer = &m_context.provider->getTimer(),
        .enable_mining_ticker = true,
        .init_default_slicer = true,
    });

    m_downstream_server->setRegisterCallback([this](
        std::shared_ptr<ClientSession> session,
        const stratum::capnp::RegisterRequest::Reader& req) {
        onClientRegister(session, req);
    });

    m_downstream_server->setCustomJobProvider([this](const ClientSession& session) {
        return onClientGetJob(session);
    });

    m_downstream_server->setDisconnectCallback([this](uint32_t session_id) {
        onClientDisconnect(session_id);
    });

    m_downstream_server->setAsyncShareCallback([this](
        const stratum::capnp::SubmitShare::Reader& share,
        std::shared_ptr<ClientSession> session) -> kj::Promise<StratumTcpServer::ShareResult> {
        return handleDownstreamShare(share, session);
    });
}

StratumRouter::~StratumRouter() {
    stop();
}

void StratumRouter::stop() {
    m_running.store(false);
    m_share_tracker.clear();
    for (auto& upstream : m_upstreams) {
        upstream->connected.store(false);
        upstream->connecting = false;
        upstream->stream = nullptr;
    }
    m_downstream_receiver = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_routes_mutex);
        m_session_routes.clear();
    }
    {
        std::lock_guard<std::mutex> lock(m_job_map_mutex);
        m_virtual_jobs.clear();
        for (auto& history : m_virtual_job_history) {
            history.clear();
        }
    }
}

bool StratumRouter::isUpstreamConnected(size_t idx) const {
    if (idx < m_upstreams.size()) {
        return m_upstreams[idx]->connected.load();
    }
    return false;
}

size_t StratumRouter::activeWorkersOnUpstream(size_t idx) const {
    std::lock_guard<std::mutex> lock(m_routes_mutex);
    if (idx < m_upstreams.size()) {
        return m_upstreams[idx]->worker_count;
    }
    return 0;
}

uint64_t StratumRouter::allocatedHashrateOnUpstream(size_t idx) const {
    std::lock_guard<std::mutex> lock(m_routes_mutex);
    if (idx < m_upstreams.size()) {
        return m_upstreams[idx]->allocated_hashrate;
    }
    return 0;
}

kj::Promise<void> StratumRouter::start() {
    for (size_t i = 0; i < m_upstreams.size(); ++i) {
        connectUpstream(i).detach([](kj::Exception&&) {});
    }

    return listenDownstream();
}

kj::Promise<void> StratumRouter::connectUpstream(size_t idx) {
    if (!m_running.load() || idx >= m_upstreams.size()) {
        return kj::READY_NOW;
    }

    auto& upstream = *m_upstreams[idx];
    if (upstream.connected.load() || upstream.connecting) {
        return kj::READY_NOW;
    }
    upstream.connecting = true;

    SL_LOG_INFO("[UPSTREAM] Connecting: peer=" << upstream.config.endpoint.to_string());

    return upstream.config.endpoint.connect(m_context)
        .then([this, idx](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            auto& upstream = *m_upstreams[idx];
            upstream.stream = kj::mv(stream);
            upstream.has_upstream_target = false;
            upstream.upstream_target = target_from_difficulty(1.0);

            UpstreamRegistrationConfig reg_cfg;
            reg_cfg.user_identity = !m_config.identity.empty() ? m_config.identity : "stratum-router";
            reg_cfg.nominal_hashrate = m_config.nominal_hashrate;
            reg_cfg.user_agent = m_config.user_agent;
            reg_cfg.expected_magic = m_config.magic;

            return performUpstreamRegistration(
                       *upstream.stream, upstream.config.endpoint.to_string(), reg_cfg)
                .then([this, idx](UpstreamSessionInfo info) {
                    auto& upstream = *m_upstreams[idx];
                    upstream.server_identity = std::move(info.server_identity);
                    upstream.server_agent = std::move(info.server_agent);
                    upstream.session_extranonce = std::move(info.session_extranonce);
                    upstream.has_job = false;
                    upstream.downstream_job.clear();
                    upstream.connecting = false;
                    upstream.connected.store(true);
                });
        })
        .then([this, idx]() -> kj::Promise<void> {
            upstreamReadLoop(idx).detach([this, idx](kj::Exception&& e) {
                // Teardown cancels the pending read; that is not a failure.
                if (m_running.load()) {
                    SL_LOG_WARN("[UPSTREAM] " << m_upstreams[idx]->name() << " disconnected: "
                                << e.getDescription().cStr());
                }
                handleUpstreamDisconnect(idx);

                if (!m_running.load()) {
                    return;
                }
                m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this, idx]() {
                    return connectUpstream(idx);
                }).detach([](kj::Exception&&) {});
            });
            return kj::READY_NOW;
        })
        .catch_([this, idx](kj::Exception&& e) -> kj::Promise<void> {
            auto& upstream = *m_upstreams[idx];
            upstream.connecting = false;
            // Teardown cancels the pending connect; that is not a failure.
            if (m_running.load()) {
                SL_LOG_WARN("[UPSTREAM] " << upstream.config.endpoint.to_string() << " connection failed: "
                            << e.getDescription().cStr() << ". Retrying in 2s...");
            }
            handleUpstreamDisconnect(idx);

            if (!m_running.load()) {
                return kj::READY_NOW;
            }
            return m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this, idx]() {
                return connectUpstream(idx);
            });
        });
}

kj::Promise<void> StratumRouter::upstreamReadLoop(size_t idx) {
    if (!m_running.load() || idx >= m_upstreams.size() || m_upstreams[idx]->stream.get() == nullptr) {
        return kj::READY_NOW;
    }

    auto& upstream = *m_upstreams[idx];
    return runFramedMessageLoop(*upstream.stream, upstream.name(), [this, idx]() {
        return m_running.load() && idx < m_upstreams.size() && m_upstreams[idx]->stream.get() != nullptr;
    }, [this, idx](const stratum::capnp::StratumMessage::Reader& msg) {
        handleUpstreamMessage(idx, msg);
    });
}

void StratumRouter::handleUpstreamMessage(size_t idx, const stratum::capnp::StratumMessage::Reader& msg) {
    if (msg.isMiningJob()) {
        cacheJob(idx, msg.getMiningJob());
        if (m_config.mode == RouterMode::WEIGHTED) {
            // All sessions share one job. Publish the active upstream's jobs
            // immediately and cache the rest until the rotation selects them.
            size_t active = m_active_upstream_idx.load();
            if (idx != active) {
                bool active_ready = active < m_upstreams.size() &&
                                    m_upstreams[active]->connected.load() &&
                                    m_upstreams[active]->has_job;
                if (active_ready) {
                    return;
                }
                setActiveUpstream(idx);
            }
            publishJob(idx);
            return;
        }
        if (evaluateSwitchOnJob(idx)) {
            setActiveUpstream(idx);
        }
        publishJob(idx);
    } else if (msg.isSetTarget()) {
        auto set_target = msg.getSetTarget();
        std::array<uint8_t, 32> target{};
        std::memcpy(target.data(), set_target.getTarget().begin(), 32);
        auto& upstream = *m_upstreams[idx];
        upstream.upstream_target = target;
        upstream.has_upstream_target = true;
        SL_LOG_INFO("[UPSTREAM] " << upstream.name() << " set target: diff "
                    << format_difficulty(difficulty_from_target(upstream.upstream_target)));
    } else if (msg.isShareResponse()) {
        m_share_tracker.handleShareResponse(idx, msg.getShareResponse(), m_downstream_server.get());
    }
}

void StratumRouter::handleUpstreamDisconnect(size_t idx) {
    if (idx >= m_upstreams.size()) {
        return;
    }

    auto& upstream = *m_upstreams[idx];
    bool was_connected = upstream.connected.exchange(false);
    upstream.connecting = false;
    upstream.stream = nullptr;
    upstream.has_job = false;
    upstream.downstream_job.clear();
    upstream.session_extranonce.clear();
    upstream.has_upstream_target = false;

    m_share_tracker.cancelUpstreamShares(idx);
    clearVirtualJobs(idx);

    if (!m_running.load()) {
        return;
    }

    if (!was_connected) {
        return;
    }

    size_t active = m_active_upstream_idx.load();
    if (idx == active) {
        size_t next = selectFleetFailover();
        if (next != kNoUpstream) {
            SL_LOG_INFO("[ROUTE] Switching active upstream to " << m_upstreams[next]->name());
            setActiveUpstream(next);
            if (m_upstreams[next]->has_job) {
                publishJob(next);
            }
        }
    }
}

size_t StratumRouter::pickWeightedUpstreamLocked() {
    if (m_weight_credits.size() != m_upstreams.size()) {
        m_weight_credits.assign(m_upstreams.size(), 0.0);
    }

    double total_weight = 0.0;
    size_t selected = kNoUpstream;
    double best_credit = -std::numeric_limits<double>::infinity();

    for (size_t i = 0; i < m_upstreams.size(); ++i) {
        const auto& upstream = *m_upstreams[i];
        if (!upstream.connected.load() || !upstream.has_job || upstream.config.weight <= 0.0) {
            continue;
        }
        m_weight_credits[i] += upstream.config.weight;
        total_weight += upstream.config.weight;
        if (m_weight_credits[i] > best_credit) {
            best_credit = m_weight_credits[i];
            selected = i;
        }
    }

    if (selected == kNoUpstream || total_weight <= 0.0) {
        return kNoUpstream;
    }

    // Consume one full round of credit from the winner. The long-run selection
    // ratio then matches the configured weights exactly.
    m_weight_credits[selected] -= total_weight;
    return selected;
}

void StratumRouter::rotateWeighted() {
    advanceWeightedRotation(1);
}

void StratumRouter::advanceWeightedRotation(int64_t ticks) {
    if (!m_running.load() || m_config.mode != RouterMode::WEIGHTED ||
        m_upstreams.empty() || ticks <= 0) {
        return;
    }

    size_t selected = kNoUpstream;
    {
        std::lock_guard<std::mutex> lock(m_routes_mutex);
        for (int64_t i = 0; i < ticks; ++i) {
            selected = pickWeightedUpstreamLocked();
            if (selected == kNoUpstream) {
                break;
            }
        }
    }

    if (selected == kNoUpstream || selected == m_active_upstream_idx.load()) {
        return;
    }

    setActiveUpstream(selected);
    if (m_upstreams[selected]->has_job) {
        publishJob(selected);
    }
}

void StratumRouter::recordWeightedWork(double work) {
    if (!m_running.load() || m_config.mode != RouterMode::WEIGHTED || work <= 0.0) {
        return;
    }

    // Size one quantum from the fleet's measured hashrate so a quantum is
    // roughly rotation_interval_s of delivered work. The schedule advances on
    // share work rather than a wall clock, so a quiet fleet does not rotate and
    // an upstream's share of delivered work stays exactly proportional.
    const auto now = std::chrono::steady_clock::now();
    bool refresh_quantum = false;
    {
        std::lock_guard<std::mutex> lock(m_routes_mutex);
        refresh_quantum = m_work_quantum <= 0.0 ||
                          now - m_quantum_updated >= std::chrono::seconds(1);
    }

    double hashrate = 0.0;
    if (refresh_quantum && m_downstream_server) {
        hashrate = m_downstream_server->getMiningStats().estimated_hashrate_h_s;
    }

    int64_t ticks = 0;
    {
        std::lock_guard<std::mutex> lock(m_routes_mutex);
        if (refresh_quantum) {
            m_work_quantum = hashrate * m_config.rotation_interval_s / 4294967296.0;
            m_quantum_updated = now;
        }
        if (m_work_quantum <= 0.0) {
            return;
        }
        // A single oversized share must not stall rotation in an unbounded tick
        // loop; cap the work it can contribute.
        constexpr int64_t kMaxTicksPerShare = 1024;
        const double max_work = m_work_quantum * static_cast<double>(kMaxTicksPerShare);
        m_work_since_rotation += (work < max_work) ? work : max_work;
        ticks = static_cast<int64_t>(m_work_since_rotation / m_work_quantum);
        if (ticks <= 0) {
            return;
        }
        m_work_since_rotation -= static_cast<double>(ticks) * m_work_quantum;
    }

    advanceWeightedRotation(ticks);
}

size_t StratumRouter::selectUpstreamLocked() {
    if (m_upstreams.empty()) {
        return 0;
    }

    size_t active = m_active_upstream_idx.load();
    if (active < m_upstreams.size() && m_upstreams[active]->connected.load()) {
        return active;
    }
    for (size_t i = 0; i < m_upstreams.size(); ++i) {
        if (m_upstreams[i]->connected.load()) {
            return i;
        }
    }
    return active < m_upstreams.size() ? active : 0;
}

size_t StratumRouter::selectFleetFailover() {
    size_t best = kNoUpstream;
    if (m_config.mode == RouterMode::HIGHEST_REWARD) {
        for (size_t i = 0; i < m_upstreams.size(); ++i) {
            const auto& upstream = *m_upstreams[i];
            if (!upstream.connected.load()) {
                continue;
            }
            if (best == kNoUpstream ||
                upstream.last_height > m_upstreams[best]->last_height ||
                (upstream.last_height == m_upstreams[best]->last_height &&
                 upstream.last_reward_sats > m_upstreams[best]->last_reward_sats)) {
                best = i;
            }
        }
        return best;
    }

    if (m_config.mode == RouterMode::WEIGHTED) {
        double best_credit = -std::numeric_limits<double>::infinity();
        for (size_t i = 0; i < m_upstreams.size(); ++i) {
            const auto& upstream = *m_upstreams[i];
            if (!upstream.connected.load() || !upstream.has_job) {
                continue;
            }
            double credit = i < m_weight_credits.size() ? m_weight_credits[i] : 0.0;
            if (best == kNoUpstream || credit > best_credit) {
                best = i;
                best_credit = credit;
            }
        }
        if (best != kNoUpstream) {
            return best;
        }
    }

    for (size_t i = 0; i < m_upstreams.size(); ++i) {
        if (m_upstreams[i]->connected.load()) {
            return i;
        }
    }
    return kNoUpstream;
}

void StratumRouter::moveRouteLocked(SessionRoute& route, size_t new_idx) {
    if (new_idx >= m_upstreams.size() || route.upstream_idx == new_idx) {
        return;
    }
    if (route.upstream_idx < m_upstreams.size()) {
        auto& old_upstream = *m_upstreams[route.upstream_idx];
        if (old_upstream.allocated_hashrate >= route.nominal_hashrate) {
            old_upstream.allocated_hashrate -= route.nominal_hashrate;
        } else {
            old_upstream.allocated_hashrate = 0;
        }
        if (old_upstream.worker_count > 0) {
            --old_upstream.worker_count;
        }
    }
    auto& new_upstream = *m_upstreams[new_idx];
    new_upstream.allocated_hashrate += route.nominal_hashrate;
    ++new_upstream.worker_count;
    route.upstream_idx = new_idx;
}

void StratumRouter::setActiveUpstream(size_t idx) {
    if (idx >= m_upstreams.size()) {
        return;
    }
    auto& upstream = *m_upstreams[idx];
    size_t previous = m_active_upstream_idx.load();
    m_active_upstream_idx.store(idx);
    m_active_height = upstream.last_height;
    m_active_prev_hash = upstream.last_prev_hash;
    m_active_reward_sats = upstream.last_reward_sats;

    if (previous == idx) {
        return;
    }

    SL_LOG_INFO("[ROUTE] Active upstream is now " << upstream.name()
                << " (" << upstream.config.endpoint.to_string() << ")");

    std::lock_guard<std::mutex> lock(m_routes_mutex);
    for (auto& [session_id, route] : m_session_routes) {
        (void)session_id;
        if (route.upstream_idx != idx) {
            moveRouteLocked(route, idx);
        }
    }
}

void StratumRouter::reassignOrphans(size_t publishing_idx) {
    std::vector<RerouteMove> moves;
    {
        std::lock_guard<std::mutex> lock(m_routes_mutex);
        for (auto& [session_id, route] : m_session_routes) {
            if (route.upstream_idx < m_upstreams.size() &&
                m_upstreams[route.upstream_idx]->connected.load()) {
                continue;
            }
            size_t new_idx = selectUpstreamLocked();
            if (new_idx == route.upstream_idx || new_idx >= m_upstreams.size() ||
                !m_upstreams[new_idx]->connected.load()) {
                continue;
            }
            moveRouteLocked(route, new_idx);
            moves.push_back(RerouteMove{session_id, new_idx});
        }
    }

    if (moves.empty()) {
        return;
    }

    std::unordered_map<size_t, std::vector<uint32_t>> groups;
    for (const auto& move : moves) {
        if (move.new_upstream_idx == publishing_idx) {
            continue;
        }
        groups[move.new_upstream_idx].push_back(move.session_id);
    }

    SL_LOG_INFO("[ROUTE] Re-routed " << moves.size() << " orphaned session(s)");

    for (auto& [idx, session_ids] : groups) {
        auto& upstream = *m_upstreams[idx];
        if (!upstream.downstream_job.empty()) {
            broadcastToSessionIds(upstream.downstream_job, session_ids);
        }
    }
}

void StratumRouter::cacheJob(size_t idx, const stratum::capnp::MiningJob::Reader& job) {
    auto& upstream = *m_upstreams[idx];
    auto& cached = upstream.cached_job;

    upstream.has_job = true;
    cached.job_id = job.getJobId();
    cached.version_rolling_mask = job.getVersionRollingMask();
    cached.coinbase_version = job.getCoinbaseVersion();

    auto script_sig_head = job.getScriptSigHead();
    cached.script_sig_head.assign(script_sig_head.begin(), script_sig_head.end());
    auto script_sig_tail = job.getScriptSigTail();
    cached.script_sig_tail.assign(script_sig_tail.begin(), script_sig_tail.end());
    auto template_graffiti = job.getTemplateGraffiti();
    cached.template_graffiti.assign(template_graffiti.begin(), template_graffiti.end());

    cached.coinbase_sequence = job.getCoinbaseSequence();
    auto template_vouts = job.getTemplateVouts();
    cached.template_vouts.assign(template_vouts.begin(), template_vouts.end());
    cached.template_vout_count = job.getTemplateVoutCount();
    cached.coinbase_lock_time = job.getCoinbaseLockTime();

    auto merkle_path = job.getMerklePath();
    cached.merkle_path.assign(merkle_path.begin(), merkle_path.end());

    cached.version = job.getVersion();
    auto prev_hash = job.getPrevHash();
    if (prev_hash.size() == 32) {
        std::memcpy(cached.prev_hash.data(), prev_hash.begin(), 32);
        std::memcpy(upstream.last_prev_hash.data(), prev_hash.begin(), 32);
    } else {
        cached.prev_hash.fill(0);
        upstream.last_prev_hash.fill(0);
    }

    cached.ntime = job.getNtime();
    cached.nbits = job.getNbits();
    cached.height = job.getHeight();
    upstream.last_height = cached.height;

    cached.total_sats = job.getTotalSats();
    upstream.last_reward_sats = cached.total_sats;
    cached.unallocated_sats = job.getUnallocatedSats();
    cached.tx_count = job.getTxCount();
    cached.coinbase_weight_budget = job.getCoinbaseWeightBudget();
    cached.template_vout_count = job.getTemplateVoutCount();
    cached.graffiti_budget = job.getGraffitiBudget();
    cached.script_sig_len = job.getScriptSigLen();
}

bool StratumRouter::evaluateSwitchOnJob(size_t idx) {
    if (idx >= m_upstreams.size() || m_config.mode == RouterMode::WEIGHTED) {
        return false;
    }

    const auto& upstream = *m_upstreams[idx];
    size_t active = m_active_upstream_idx.load();
    if (active >= m_upstreams.size()) {
        return false;
    }

    if (idx == active) {
        m_active_height = upstream.last_height;
        m_active_prev_hash = upstream.last_prev_hash;
        m_active_reward_sats = upstream.last_reward_sats;
        return false;
    }

    if (m_config.mode == RouterMode::HIGHEST_REWARD) {
        if (upstream.last_height > m_active_height) {
            SL_LOG_INFO("[ROUTE] " << upstream.name() << " has a newer tip at height "
                        << upstream.last_height);
            return true;
        }
        if (!m_upstreams[active]->connected.load()) {
            return true;
        }
        if (upstream.last_height == m_active_height &&
            upstream.last_prev_hash == m_active_prev_hash &&
            upstream.last_reward_sats > m_active_reward_sats) {
            SL_LOG_INFO("[ROUTE] " << upstream.name() << " offers a higher reward ("
                        << upstream.last_reward_sats << " sats)");
            return true;
        }
        return false;
    }

    if (!m_upstreams[active]->connected.load()) {
        for (size_t i = 0; i < idx; ++i) {
            if (m_upstreams[i]->connected.load()) {
                return false;
            }
        }
        return true;
    }
    return idx < active;
}

void StratumRouter::publishJob(size_t idx) {
    if (!m_running.load() || idx >= m_upstreams.size()) {
        return;
    }

    // Only the active upstream's job is multicast downstream. Inactive jobs
    // stay cached until a rotation or failover makes them active.
    if (idx != m_active_upstream_idx.load()) {
        return;
    }

    auto& upstream = *m_upstreams[idx];
    if (!upstream.has_job) {
        return;
    }

    reassignOrphans(idx);

    uint32_t virtual_job_id = 0;
    {
        std::lock_guard<std::mutex> lock(m_job_map_mutex);
        virtual_job_id = m_next_virtual_job_id++;
        if (m_next_virtual_job_id == 0) {
            m_next_virtual_job_id = 1;
        }
    }

    ::capnp::MallocMessageBuilder out_msg;
    auto root = out_msg.initRoot<stratum::capnp::StratumMessage>();
    auto out_job = root.initMiningJob();
    const auto& cached = upstream.cached_job;

    out_job.setJobId(virtual_job_id);
    out_job.setVersionRollingMask(cached.version_rolling_mask);
    out_job.setCoinbaseVersion(cached.coinbase_version);

    std::vector<uint8_t> downstream_head = cached.script_sig_head;
    if (!upstream.session_extranonce.empty()) {
        downstream_head.insert(downstream_head.end(),
                               upstream.session_extranonce.begin(),
                               upstream.session_extranonce.end());
    }
    out_job.setScriptSigHead(capnp::Data::Reader(downstream_head.data(), downstream_head.size()));
    out_job.setScriptSigTail(capnp::Data::Reader(cached.script_sig_tail.data(), cached.script_sig_tail.size()));
    out_job.setTemplateGraffiti(capnp::Data::Reader(cached.template_graffiti.data(), cached.template_graffiti.size()));
    out_job.setCoinbaseSequence(cached.coinbase_sequence);
    out_job.setTemplateVoutCount(cached.template_vout_count);
    out_job.setTemplateVouts(capnp::Data::Reader(cached.template_vouts.data(), cached.template_vouts.size()));
    out_job.setCoinbaseLockTime(cached.coinbase_lock_time);
    out_job.setMerklePath(capnp::Data::Reader(cached.merkle_path.data(), cached.merkle_path.size()));
    out_job.setVersion(cached.version);
    out_job.setPrevHash(capnp::Data::Reader(cached.prev_hash.data(), cached.prev_hash.size()));
    out_job.setNtime(cached.ntime);
    out_job.setNbits(cached.nbits);
    out_job.setHeight(cached.height);
    out_job.setTotalSats(cached.total_sats);
    out_job.setUnallocatedSats(cached.unallocated_sats);
    out_job.setTxCount(cached.tx_count);
    out_job.setCoinbaseWeightBudget(cached.coinbase_weight_budget);
    out_job.setGraffitiBudget(cached.graffiti_budget);
    out_job.setScriptSigLen(cached.script_sig_len);

    auto words = capnp::messageToFlatArray(out_msg);
    auto bytes = words.asBytes();
    if (bytes.size() > MAX_FRAME_SIZE) {
        SL_LOG_ERROR("[JOB] Refusing to broadcast MiningJob: payload exceeds 16 KiB ceiling ("
                     << bytes.size() << " bytes)");
        return;
    }
    std::vector<uint8_t> payload(bytes.begin(), bytes.end());

    auto snapshot = std::make_shared<const UpstreamState::CachedJob>(cached);
    {
        std::lock_guard<std::mutex> lock(m_job_map_mutex);
        m_virtual_jobs[virtual_job_id] = VirtualJobMapping{idx, cached.job_id, std::move(snapshot)};
        auto& history = m_virtual_job_history[idx];
        history.push_back(virtual_job_id);
        while (history.size() > kMaxVirtualJobsPerUpstream) {
            uint32_t expired = history.front();
            history.pop_front();
            m_virtual_jobs.erase(expired);
        }
    }

    upstream.downstream_job = payload;
    SL_LOG_INFO("[JOB] Broadcasting: id=" << virtual_job_id
                << " height=" << cached.height
                << " reward=" << cached.total_sats << " sats"
                << " upstream=" << upstream.name());
    m_downstream_server->setNetworkTarget(target_from_nbits(cached.nbits));
    m_downstream_server->setCurrentJob(payload);
    broadcastToUpstreamSessions(idx, payload);
}

void StratumRouter::broadcastToUpstreamSessions(size_t idx, const std::vector<uint8_t>& payload) {
    if (payload.empty()) {
        return;
    }
    m_downstream_server->broadcastToFilter(payload, [this, idx](const ClientSession& session) {
        std::lock_guard<std::mutex> lock(m_routes_mutex);
        auto it = m_session_routes.find(session.session_id);
        return it != m_session_routes.end() && it->second.upstream_idx == idx;
    });
}

void StratumRouter::broadcastToSessionIds(const std::vector<uint8_t>& payload,
                                          const std::vector<uint32_t>& session_ids) {
    if (payload.empty() || session_ids.empty()) {
        return;
    }
    auto targets = std::make_shared<std::unordered_set<uint32_t>>(session_ids.begin(), session_ids.end());
    m_downstream_server->broadcastToFilter(payload, [targets](const ClientSession& session) {
        return targets->contains(session.session_id);
    });
}

void StratumRouter::clearVirtualJobs(size_t idx) {
    std::lock_guard<std::mutex> lock(m_job_map_mutex);
    for (auto it = m_virtual_jobs.begin(); it != m_virtual_jobs.end();) {
        if (it->second.upstream_idx == idx) {
            it = m_virtual_jobs.erase(it);
        } else {
            ++it;
        }
    }
    if (idx < m_virtual_job_history.size()) {
        m_virtual_job_history[idx].clear();
    }
}

void StratumRouter::onClientRegister(
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    if (m_upstreams.empty() || !session) {
        return;
    }

    std::string identity = req.getUserIdentity().cStr();
    uint64_t nominal_hashrate = req.getNominalHashRate();

    size_t upstream_idx = 0;
    size_t workers_now = 0;
    {
        std::lock_guard<std::mutex> lock(m_routes_mutex);
        upstream_idx = selectUpstreamLocked();

        auto& upstream = *m_upstreams[upstream_idx];
        upstream.allocated_hashrate += nominal_hashrate;
        ++upstream.worker_count;
        workers_now = upstream.worker_count;
        m_session_routes[session->session_id] = SessionRoute{
            upstream_idx, nominal_hashrate
        };
    }

    auto& upstream = *m_upstreams[upstream_idx];
    if (upstream.has_upstream_target) {
        session->target = upstream.upstream_target;
    }

    SL_LOG_INFO("[ROUTE] conn=" << session->session_id
                << " user=" << identity
                << " agent=" << req.getUserAgent().cStr()
                << " upstream=" << upstream.name()
                << " workers=" << workers_now);
}

std::vector<uint8_t> StratumRouter::onClientGetJob(const ClientSession& session) {
    size_t upstream_idx = kNoUpstream;
    {
        std::lock_guard<std::mutex> lock(m_routes_mutex);
        auto it = m_session_routes.find(session.session_id);
        if (it != m_session_routes.end()) {
            upstream_idx = it->second.upstream_idx;
        }
    }

    if (upstream_idx == kNoUpstream) {
        upstream_idx = m_active_upstream_idx.load();
    }
    if (upstream_idx >= m_upstreams.size()) {
        return {};
    }
    return m_upstreams[upstream_idx]->downstream_job;
}

void StratumRouter::onClientDisconnect(uint32_t session_id) {
    std::lock_guard<std::mutex> lock(m_routes_mutex);
    auto it = m_session_routes.find(session_id);
    if (it == m_session_routes.end()) {
        return;
    }

    const auto& route = it->second;
    if (route.upstream_idx < m_upstreams.size()) {
        auto& upstream = *m_upstreams[route.upstream_idx];
        if (upstream.allocated_hashrate >= route.nominal_hashrate) {
            upstream.allocated_hashrate -= route.nominal_hashrate;
        } else {
            upstream.allocated_hashrate = 0;
        }
        if (upstream.worker_count > 0) {
            --upstream.worker_count;
        }
        SL_LOG_INFO("[ROUTE] conn=" << session_id
                    << " released upstream=" << upstream.name()
                    << " workers_remaining=" << upstream.worker_count);
    }
    m_session_routes.erase(it);
}

kj::Promise<StratumTcpServer::ShareResult> StratumRouter::handleDownstreamShare(
    const stratum::capnp::SubmitShare::Reader& share,
    std::shared_ptr<ClientSession> session) {

    // The downstream server validated this share against the session target,
    // so that target's difficulty is the work the miner delivered.
    const double share_diff = session ? difficulty_from_target(session->target) : 0.0;

    VirtualJobMapping mapping;
    {
        std::lock_guard<std::mutex> lock(m_job_map_mutex);
        auto it = m_virtual_jobs.find(share.getJobId());
        if (it == m_virtual_jobs.end()) {
            StratumTcpServer::ShareResult result;
            result.status = stratum::capnp::ShareStatus::STALE;
            result.reason = "stale-job";
            return kj::Promise<StratumTcpServer::ShareResult>(result);
        }
        mapping = it->second;
    }

    size_t upstream_idx = mapping.upstream_idx;
    if (upstream_idx >= m_upstreams.size() ||
        !m_upstreams[upstream_idx]->connected.load() ||
        m_upstreams[upstream_idx]->stream.get() == nullptr ||
        !mapping.job) {
        StratumTcpServer::ShareResult result;
        result.status = stratum::capnp::ShareStatus::STALE;
        result.reason = "upstream-disconnected";
        return kj::Promise<StratumTcpServer::ShareResult>(result);
    }

    auto& upstream = *m_upstreams[upstream_idx];
    const auto& job = *mapping.job;

    auto graffiti_reader = share.getMinerGraffiti();
    std::span<const uint8_t> miner_graffiti(
        reinterpret_cast<const uint8_t*>(graffiti_reader.begin()),
        graffiti_reader.size());

    auto vouts_reader = share.getMinerVouts();
    std::span<const uint8_t> miner_vouts(
        reinterpret_cast<const uint8_t*>(vouts_reader.begin()),
        vouts_reader.size());
    uint16_t miner_vout_count = share.getMinerVoutCount();

    uint64_t miner_total_sats = 0;
    bool payout_cached = false;
    std::array<uint8_t, 32> current_payout_hash{};
    if (session) {
        current_payout_hash = sha256(miner_vouts);
        if (session->has_payout_hash &&
            session->last_payout_count == miner_vout_count &&
            session->last_payout_hash == current_payout_hash) {
            miner_total_sats = session->last_payout_total_sats;
            payout_cached = miner_total_sats <= job.unallocated_sats;
        }
    }

    if (!payout_cached) {
        std::string reason;
        std::string detail;
        if (!validate_miner_vouts(miner_vouts, miner_vout_count, job.unallocated_sats,
                                  /*allow_unallocated=*/true,
                                  m_config.allow_non_standard_payouts,
                                  miner_total_sats, reason, detail)) {
            StratumTcpServer::ShareResult result;
            result.status = stratum::capnp::ShareStatus::REJECTED;
            result.reason = reason;
            result.block_found = false;
            return kj::Promise<StratumTcpServer::ShareResult>(result);
        }
        if (session) {
            session->last_payout_hash = current_payout_hash;
            session->last_payout_count = miner_vout_count;
            session->last_payout_total_sats = miner_total_sats;
            session->has_payout_hash = true;
        }
    }

    auto miner_extranonce_reader = share.getMinerExtranonce();
    std::span<const uint8_t> miner_extranonce(
        miner_extranonce_reader.begin(), miner_extranonce_reader.size());
    std::span<const uint8_t> session_extranonce = session
        ? std::span<const uint8_t>(session->session_extranonce)
        : std::span<const uint8_t>();
    std::vector<uint8_t> full_miner_extranonce =
        reconstruct_miner_extranonce(miner_extranonce, session_extranonce);

    std::vector<uint8_t> downstream_head = job.script_sig_head;
    if (!upstream.session_extranonce.empty()) {
        downstream_head.insert(downstream_head.end(),
                               upstream.session_extranonce.begin(),
                               upstream.session_extranonce.end());
    }

    uint32_t version = share.getVersion() != 0 ? share.getVersion() : job.version;
    uint32_t ntime = share.getNtime() != 0 ? share.getNtime() : job.ntime;

    auto pow = evaluate_share_pow(
        job.coinbase_version,
        downstream_head,
        job.script_sig_tail,
        full_miner_extranonce,
        job.template_graffiti,
        miner_graffiti,
        miner_vouts,
        miner_vout_count,
        job.template_vouts,
        job.template_vout_count,
        job.coinbase_sequence,
        job.coinbase_lock_time,
        job.merkle_path,
        version,
        job.prev_hash,
        ntime,
        job.nbits,
        share.getNonce());

    bool meets_upstream = pow.block_found ||
        !upstream.has_upstream_target ||
        check_target(pow.header_hash, upstream.upstream_target);
    if (!meets_upstream) {
        // Absorbed locally, but the work still counts toward the weighted
        // rotation.
        recordWeightedWork(share_diff);
        StratumTcpServer::ShareResult result;
        result.status = stratum::capnp::ShareStatus::ACCEPTED;
        result.reason = "";
        result.block_found = false;
        return kj::Promise<StratumTcpServer::ShareResult>(result);
    }

    auto tracked = m_share_tracker.trackShare(
        upstream_idx, share.getShareId(), session ? session->session_id : 0);
    uint8_t upstream_share_id = tracked.upstream_share_id;

    std::vector<uint8_t> forwarded_extranonce;
    if (!upstream.session_extranonce.empty()) {
        forwarded_extranonce.insert(forwarded_extranonce.end(),
                                    upstream.session_extranonce.begin(),
                                    upstream.session_extranonce.end());
    }
    forwarded_extranonce.insert(forwarded_extranonce.end(),
                                full_miner_extranonce.begin(),
                                full_miner_extranonce.end());

    ::capnp::MallocMessageBuilder forward_msg;
    auto root = forward_msg.initRoot<stratum::capnp::StratumMessage>();
    auto forwarded_share = root.initSubmitShare();
    forwarded_share.setShareId(upstream_share_id);
    forwarded_share.setJobId(mapping.real_job_id);
    forwarded_share.setNonce(share.getNonce());
    forwarded_share.setNtime(share.getNtime());
    forwarded_share.setVersion(share.getVersion());
    forwarded_share.setMinerExtranonce(
        capnp::Data::Reader(forwarded_extranonce.data(), forwarded_extranonce.size()));
    forwarded_share.setMinerGraffiti(share.getMinerGraffiti());
    if (share.hasMinerVouts()) {
        forwarded_share.setMinerVouts(share.getMinerVouts());
        forwarded_share.setMinerVoutCount(share.getMinerVoutCount());
    }

    writeFrame(*upstream.stream, forward_msg).detach([this, upstream_idx, upstream_share_id](kj::Exception&&) {
        m_share_tracker.handleWriteFailure(upstream_idx, upstream_share_id);
    });

    recordWeightedWork(share_diff);
    return kj::mv(tracked.promise);
}

kj::Promise<void> StratumRouter::listenDownstream() {
    SL_LOG_INFO("[NET] Listening: peer=" << m_config.listen_endpoint.to_string() << " role=downstream");

    return m_config.listen_endpoint.listen(m_context)
        .then([this](kj::Own<kj::ConnectionReceiver> receiver) {
            m_downstream_receiver = kj::mv(receiver);
            return runServerAcceptLoop(*m_downstream_receiver, *m_downstream_server);
        });
}

} // namespace stratum_local
