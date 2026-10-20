#include "stratum-local/stratum_pool.h"
#include <cstring>
#include <algorithm>

namespace stratum_local {

namespace {

kj::Promise<void> readExact(kj::AsyncInputStream& stream, uint8_t* buffer, size_t remaining) {
    return stream.read(buffer, 1, remaining).then([&stream, buffer, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Stream disconnected unexpectedly");
        }
        if (amount >= remaining) {
            return kj::READY_NOW;
        }
        return readExact(stream, buffer + amount, remaining - amount);
    });
}

kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, capnp::MessageBuilder& msg) {
    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    uint32_t len = static_cast<uint32_t>(bytes.size());
    uint32_t len_be = htonl(len);

    auto buffer = kj::heapArray<uint8_t>(4 + len);
    std::memcpy(buffer.begin(), &len_be, 4);
    std::memcpy(buffer.begin() + 4, bytes.begin(), len);

    auto slice = buffer.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

} // anonymous namespace

StratumPool::StratumPool(kj::AsyncIoContext& context, PoolConfig config)
    : m_context(context),
      m_config(std::move(config)),
      m_ledger(m_config.pplns) {

    VardiffConfig vcfg = m_config.vardiff;
    if (m_config.vardiff_min_diff != 1.0) {
        vcfg.min_difficulty = m_config.vardiff_min_diff;
    }
    vcfg.initial_difficulty = std::max(vcfg.min_difficulty, vcfg.initial_difficulty);
    m_vardiff = std::make_shared<VardiffEngine>(vcfg);

    m_downstream_server = std::make_unique<StratumTcpServer>(m_config.listen_endpoint.port);
    m_downstream_server->setVardiffEngine(m_vardiff);

    m_downstream_server->setRegisterCallback([this](std::shared_ptr<ClientSession> session, const stratum::capnp::RegisterRequest::Reader& req) {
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

StratumPool::~StratumPool() {
    stop();
}

void StratumPool::stop() {
    m_running.store(false);
    m_upstream_connected.store(false);
    m_upstream_stream = nullptr;
    m_downstream_receiver = nullptr;
}

kj::Promise<void> StratumPool::start() {
    connectUpstream().detach([](kj::Exception&&) {});
    return listenDownstream();
}

kj::Promise<void> StratumPool::connectUpstream() {
    if (!m_running.load()) return kj::READY_NOW;

    SL_LOG_INFO("[POOL] Connecting to upstream: " << m_config.upstream_endpoint.to_string());

    return m_config.upstream_endpoint.connect(m_context)
        .then([this](kj::Own<kj::AsyncIoStream> stream) mutable -> kj::Promise<void> {
            m_upstream_stream = kj::mv(stream);
            m_upstream_connected.store(true);
            SL_LOG_INFO("[POOL] Connected to upstream: " << m_config.upstream_endpoint.to_string());

            // Send RegisterRequest
            ::capnp::MallocMessageBuilder reg_msg;
            auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
            auto req = root.initRegisterRequest();
            req.setUserIdentity("stratum-pool");
            req.setNominalHashRate(0);
            req.setUserAgent(m_config.user_agent);

            return writeFrame(*m_upstream_stream, reg_msg);
        })
        .then([this]() -> kj::Promise<void> {
            return readExact(*m_upstream_stream, m_len_buf, 4);
        })
        .then([this]() -> kj::Promise<void> {
            uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(m_len_buf));
            if (length == 0 || length > MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
                return KJ_EXCEPTION(FAILED, "Invalid frame length from upstream");
            }

            auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
            auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());

            return readExact(*m_upstream_stream, bytes_ptr, length)
                .then([this, words = kj::mv(words)]() mutable {
                    capnp::FlatArrayMessageReader reader(words);
                    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
                    if (msg.isRegisterResponse()) {
                        auto resp = msg.getRegisterResponse();
                        m_upstream_worker_prefix = resp.getWorkerPrefix();
                        SL_LOG_INFO("[POOL] Registered with upstream! workerPrefix=0x"
                                    << std::hex << m_upstream_worker_prefix << std::dec
                                    << " budget=" << static_cast<int>(PrefixSlicer::leb4_budget(m_upstream_worker_prefix)));
                    }
                });
        })
        .then([this]() -> kj::Promise<void> {
            upstreamReadLoop().detach([this](kj::Exception&& e) {
                SL_LOG_WARN("[POOL] Upstream read loop terminated: " << e.getDescription().cStr());
                m_upstream_connected.store(false);
                m_upstream_stream = nullptr;
            });
            return kj::READY_NOW;
        })
        .catch_([this](kj::Exception&& e) -> kj::Promise<void> {
            m_upstream_connected.store(false);
            m_upstream_stream = nullptr;
            SL_LOG_WARN("[POOL] Upstream connection failed: " << e.getDescription().cStr() << ". Retrying in 2s...");

            if (!m_running.load()) return kj::READY_NOW;
            return m_context.provider->getTimer().afterDelay(2 * kj::SECONDS).then([this]() {
                return connectUpstream();
            });
        });
}

kj::Promise<void> StratumPool::upstreamReadLoop() {
    if (!m_running.load() || m_upstream_stream.get() == nullptr) {
        return kj::READY_NOW;
    }

    return readExact(*m_upstream_stream, m_len_buf, 4).then([this]() -> kj::Promise<void> {
        uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(m_len_buf));
        if (length == 0 || length > MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
            return KJ_EXCEPTION(FAILED, "Invalid frame length from upstream");
        }

        auto words = kj::heapArray<capnp::word>(length / sizeof(capnp::word));
        auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());

        return readExact(*m_upstream_stream, bytes_ptr, length)
            .then([this, words = kj::mv(words)]() mutable -> kj::Promise<void> {
                capnp::FlatArrayMessageReader reader(words);
                handleUpstreamMessage(reader);
                return upstreamReadLoop();
            });
    });
}

void StratumPool::handleUpstreamMessage(capnp::FlatArrayMessageReader& reader) {
    auto msg = reader.getRoot<stratum::capnp::StratumMessage>();

    if (msg.isMiningJob()) {
        auto job = msg.getMiningJob();
        synthesizeAndBroadcastJob(job);

    } else if (msg.isSetTarget()) {
        auto st = msg.getSetTarget();
        auto tgt_data = st.getTarget();
        if (tgt_data.size() == 32) {
            std::lock_guard<std::mutex> lock(m_target_mutex);
            std::memcpy(m_network_target.data(), tgt_data.begin(), 32);
            m_downstream_server->setNetworkTarget(m_network_target);
        }
    }
}

void StratumPool::synthesizeAndBroadcastJob(const stratum::capnp::MiningJob::Reader& base_job) {
    std::vector<uint8_t> base_vouts;
    uint16_t base_vout_count = 0;
    uint64_t total_sats = base_job.getTotalSats();
    uint64_t unallocated_sats = base_job.getUnallocatedSats();

    if (unallocated_sats == 0 || unallocated_sats < m_ledger.config().dust_threshold_sats || unallocated_sats > total_sats) {
        m_rejected_upstream_jobs.fetch_add(1);
        SL_LOG_ERROR("[POOL] Rejecting upstream MiningJob ID=" << base_job.getJobId()
                     << ": insufficient or invalid unallocatedSats=" << unallocated_sats
                     << " (totalSats=" << total_sats << "; upstream allocated all funds)");
        return;
    }

    if (base_job.getNbits() != 0) {
        std::lock_guard<std::mutex> lock(m_target_mutex);
        m_network_target = target_from_nbits(base_job.getNbits());
        m_downstream_server->setNetworkTarget(m_network_target);
    }

    {
        std::lock_guard<std::mutex> lock(m_template_mutex);
        m_current_upstream_job_id = base_job.getJobId();
        auto tv = base_job.getTemplateVouts();
        base_vouts.assign(tv.begin(), tv.end());
        base_vout_count = base_job.getTemplateVoutCount();
        m_current_total_sats = total_sats;
        m_current_unallocated_sats = unallocated_sats;
    }

    uint16_t synthetic_vout_count = 0;
    uint64_t downstream_unallocated_sats = 0;
    auto synthetic_vouts = m_ledger.buildTemplateVouts(
        unallocated_sats, base_vouts, base_vout_count, synthetic_vout_count, downstream_unallocated_sats);

    {
        std::lock_guard<std::mutex> lock(m_template_mutex);
        m_current_unallocated_sats = downstream_unallocated_sats;
    }

    // Build synthesized MiningJob frame
    ::capnp::MallocMessageBuilder out_msg;
    auto root = out_msg.initRoot<stratum::capnp::StratumMessage>();
    auto out_job = root.initMiningJob();

    out_job.setJobId(base_job.getJobId());
    out_job.setVersionRollingMask(base_job.getVersionRollingMask());
    uint32_t combined_prefix = PrefixSlicer::leb4_combine(
        base_job.getJobPrefix(), m_upstream_worker_prefix).value_or(base_job.getJobPrefix());
    out_job.setJobPrefix(combined_prefix);
    out_job.setCoinbaseVersion(base_job.getCoinbaseVersion());
    out_job.setScriptSigHead(base_job.getScriptSigHead());
    out_job.setCoinbaseSequence(base_job.getCoinbaseSequence());
    out_job.setTemplateVouts(capnp::Data::Reader(synthetic_vouts.data(), synthetic_vouts.size()));
    out_job.setCoinbaseLockTime(base_job.getCoinbaseLockTime());
    out_job.setScriptSigTail(base_job.getScriptSigTail());
    out_job.setMerklePath(base_job.getMerklePath());
    out_job.setVersion(base_job.getVersion());
    out_job.setPrevHash(base_job.getPrevHash());
    out_job.setNtime(base_job.getNtime());
    out_job.setNbits(base_job.getNbits());
    out_job.setHeight(base_job.getHeight());
    out_job.setTotalSats(base_job.getTotalSats());
    out_job.setUnallocatedSats(downstream_unallocated_sats);
    out_job.setTxCount(base_job.getTxCount());

    // Deduct weight consumed by pool-injected outputs from coinbaseWeightBudget (BIP Section 2.6)
    size_t added_bytes = synthetic_vouts.size() > base_vouts.size() ? (synthetic_vouts.size() - base_vouts.size()) : 0;
    uint32_t consumed_wu = static_cast<uint32_t>(added_bytes * 4);
    uint32_t base_budget = base_job.getCoinbaseWeightBudget();
    uint32_t downstream_budget = (base_budget > consumed_wu) ? (base_budget - consumed_wu) : 0;
    out_job.setCoinbaseWeightBudget(downstream_budget);

    out_job.setTemplateVoutCount(synthetic_vout_count);
    out_job.setGraffitiBudget(base_job.getGraffitiBudget());

    auto words = capnp::messageToFlatArray(out_msg);
    auto bytes = words.asBytes();

    if (bytes.size() > MAX_MINING_JOB_SIZE) {
        SL_LOG_ERROR("[POOL] Refusing to broadcast PPLNS job: payload exceeds 16 KiB ceiling (" << bytes.size() << " bytes)");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_template_mutex);
        m_latest_broadcast_job.assign(bytes.begin(), bytes.end());
    }

    m_downstream_server->setCurrentJob(m_latest_broadcast_job);
    m_downstream_server->queueBroadcast(m_latest_broadcast_job);
    m_downstream_server->processPendingBroadcasts();

    SL_LOG_INFO("[POOL] Broadcasted PPLNS job ID=" << base_job.getJobId()
                << " with " << synthetic_vout_count << " on-chain coinbase outputs (reward="
                << total_sats << " sats)");
}

void StratumPool::onClientRegister(
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    std::string identity = req.getUserIdentity().cStr();

    SL_LOG_INFO("[POOL CLIENT] Registered: ID=" << session->session_id
                << " identity=" << identity
                << " workerPrefix=0x" << std::hex << session->worker_prefix << std::dec);
}

std::vector<uint8_t> StratumPool::onClientGetJob(const ClientSession&) {
    std::lock_guard<std::mutex> lock(m_template_mutex);
    return m_latest_broadcast_job;
}

void StratumPool::onClientDisconnect(uint32_t session_id) {
    (void)session_id;
}

kj::Promise<StratumTcpServer::ShareResult> StratumPool::handleDownstreamShare(
    const stratum::capnp::SubmitShare::Reader& share,
    std::shared_ptr<ClientSession> session) {

    double diff = session ? (session->vardiff_state.current_difficulty > 0 ? session->vardiff_state.current_difficulty : 1.0) : 1.0;

    auto vouts_reader = share.getMinerVouts();
    std::span<const uint8_t> miner_vouts(
        reinterpret_cast<const uint8_t*>(vouts_reader.begin()),
        vouts_reader.size());
    uint16_t miner_vout_count = share.getMinerVoutCount();

    // Record share in PPLNS ledger directly from the miner's PoW-committed SubmitShare.minerVouts
    bool recorded = m_ledger.recordShareFromVouts(miner_vouts, miner_vout_count, diff);
    if (!recorded) {
        if (m_vardiff && session) {
            m_vardiff->recordRejectedShare(session->vardiff_state);
        }
        StratumTcpServer::ShareResult res;
        res.status = stratum::capnp::ShareStatus::INVALID_COINBASE;
        res.reason = "missing-or-invalid-miner-vouts";
        return kj::Promise<StratumTcpServer::ShareResult>(res);
    }

    std::optional<std::array<uint8_t, 32>> new_target_opt;
    if (m_vardiff && session) {
        std::array<uint8_t, 32> net_target;
        {
            std::lock_guard<std::mutex> lock(m_target_mutex);
            net_target = m_network_target;
        }
        new_target_opt = m_vardiff->recordShare(session->vardiff_state, net_target);
        if (new_target_opt.has_value()) {
            session->target = *new_target_opt;
            SL_LOG_DEBUG("[POOL VARDIFF] Session ID=" << session->session_id
                         << " user=" << session->user_identity
                         << " retargeted to diff " << format_difficulty(session->vardiff_state.current_difficulty));
        }
    }

    StratumTcpServer::ShareResult res;
    res.status = stratum::capnp::ShareStatus::ACCEPTED;
    res.reason = "pplns-share-accepted";
    res.block_found = false;
    res.new_target = new_target_opt;

    return kj::Promise<StratumTcpServer::ShareResult>(res);
}

kj::Promise<void> StratumPool::listenDownstream() {
    SL_LOG_INFO("[POOL] Listening for miners on: " << m_config.listen_endpoint.to_string());

    return m_config.listen_endpoint.listen(m_context)
        .then([this](kj::Own<kj::ConnectionReceiver> receiver) {
            m_downstream_receiver = kj::mv(receiver);
            return acceptLoop(*m_downstream_receiver);
        });
}

kj::Promise<void> StratumPool::acceptLoop(kj::ConnectionReceiver& receiver) {
    return receiver.accept().then([this, &receiver](kj::Own<kj::AsyncIoStream> client_stream) {
        m_downstream_server->acceptSession(kj::mv(client_stream)).detach([](kj::Exception&&) {});
        return acceptLoop(receiver);
    });
}

} // namespace stratum_local
