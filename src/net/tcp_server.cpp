#include "stratum-local/tcp_server.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include <kj/io.h>
#include <sstream>
#include <iomanip>
#include <iostream>
#include <cstring>
#include <ctime>

namespace stratum_local {

namespace {

kj::Promise<void> readExact(kj::AsyncInputStream& stream, uint8_t* buffer, size_t remaining) {
    return stream.read(buffer, 1, remaining).then([&stream, buffer, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Peer disconnected");
        }
        if (amount >= remaining) {
            return kj::READY_NOW;
        }
        return readExact(stream, buffer + amount, remaining - amount);
    });
}

} // anonymous namespace

std::unordered_set<uint32_t> StratumValidator::upsertAndPruneJobs(
    const MiningJobData& job,
    std::chrono::seconds expiry_dur) {

    std::lock_guard<std::mutex> lock(m_mutex);
    m_enabled.store(true, std::memory_order_relaxed);
    if (job.prev_hash != m_active_tip_prev_hash) {
        m_active_tip_prev_hash = job.prev_hash;
        m_seen_share_hashes.clear();
    }
    m_active_jobs[job.job_id] = job;

    auto now_prune = std::chrono::steady_clock::now();
    for (auto it = m_active_jobs.begin(); it != m_active_jobs.end();) {
        bool is_old_tip = (it->second.prev_hash != m_active_tip_prev_hash);
        bool is_expired = (now_prune - it->second.created_at > expiry_dur);
        bool is_latest  = (it->first == job.job_id);

        if (is_old_tip || (is_expired && !is_latest)) {
            it = m_active_jobs.erase(it);
        } else {
            ++it;
        }
    }

    std::unordered_set<uint32_t> keep_ids;
    for (const auto& [jid, _] : m_active_jobs) {
        keep_ids.insert(jid);
    }
    return keep_ids;
}

void StratumValidator::upsertJob(const MiningJobData& job) {
    (void)upsertAndPruneJobs(job);
}

std::optional<MiningJobData> StratumValidator::getJob(uint32_t job_id) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_active_jobs.find(job_id);
    if (it == m_active_jobs.end()) {
        return std::nullopt;
    }
    return it->second;
}

void StratumValidator::logShareReject(
    uint32_t share_id,
    const std::string& user_identity,
    const std::string& reason,
    const std::string& detail) {

    static thread_local uint32_t s_thread_reject_count = 0;
    static thread_local auto s_last_reject_log = std::chrono::steady_clock::time_point{};
    auto r_now = std::chrono::steady_clock::now();
    s_thread_reject_count++;
    bool should_warn = true;
    if (s_last_reject_log != std::chrono::steady_clock::time_point{}) {
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(r_now - s_last_reject_log).count();
        if (elapsed_ms < 200 && s_thread_reject_count > 5) {
            should_warn = false;
        } else if (elapsed_ms >= 1000) {
            s_thread_reject_count = 0;
            s_last_reject_log = r_now;
        }
    } else {
        s_last_reject_log = r_now;
    }

    std::ostringstream ss;
    ss << "[SHARE REJECT] #" << static_cast<unsigned int>(share_id)
       << " worker=" << user_identity
       << " reason=" << reason;
    if (!detail.empty()) {
        ss << " (" << detail << ")";
    }
    if (should_warn) {
        SL_LOG_WARN(ss.str());
    } else {
        SL_LOG_DEBUG(ss.str() << " [suppressed flood]");
    }
}

ValidatedShare StratumValidator::validateShare(
    const stratum::capnp::SubmitShare::Reader& share,
    uint32_t worker_prefix,
    const std::array<uint8_t, 32>& session_target,
    const VardiffSessionState* vardiff_state,
    const std::shared_ptr<VardiffEngine>& vardiff,
    uint64_t max_hashrate_override) {

    ValidatedShare out;
    auto reject = [&](stratum::capnp::ShareStatus status, const std::string& reason, const std::string& detail = "") -> ValidatedShare {
        out.status = status;
        out.reason = reason;
        out.detail = detail;
        return out;
    };

    // 1. Job Lookup & Tip Freshness
    uint32_t job_id = share.getJobId();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_active_jobs.find(job_id);
        if (it == m_active_jobs.end()) {
            return reject(stratum::capnp::ShareStatus::STALE_SHARE, "stale-job", "job=" + std::to_string(job_id));
        }
        if (it->second.prev_hash != m_active_tip_prev_hash) {
            return reject(stratum::capnp::ShareStatus::STALE_SHARE, "stale-prevhash", "job=" + std::to_string(job_id));
        }
        out.job = it->second;
    }
    const auto& job = out.job;

    // 2. Worker Nonce, LEB4 Prefix, Graffiti, BIP 320 Version Mask & nTime Bounds
    uint32_t worker_nonce = share.getWorkerNonce();
    auto effective_prefix_opt = PrefixSlicer::leb4_combine(job.job_prefix, worker_prefix);
    if (!effective_prefix_opt || !PrefixSlicer::is_valid_worker_nonce(worker_nonce, *effective_prefix_opt)) {
        return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "invalid-worker-prefix",
                      "workerNonce=" + std::to_string(worker_nonce) + " prefix=" + std::to_string(worker_prefix));
    }

    auto graffiti_capnp = share.getGraffiti();
    std::span<const uint8_t> graffiti(reinterpret_cast<const uint8_t*>(graffiti_capnp.begin()), graffiti_capnp.size());
    if (graffiti.size() > job.graffiti_budget) {
        return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "graffiti-budget-exceeded",
                      "len=" + std::to_string(graffiti.size()) + " budget=" + std::to_string(job.graffiti_budget));
    }

    size_t script_sig_len = job.script_sig_head.size() + 4 + graffiti.size() + job.script_sig_tail.size();
    if (script_sig_len > 100) {
        return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "scriptsig-too-long",
                      "len=" + std::to_string(script_sig_len) + " max=100");
    }

    uint32_t version_mask = (job.version_rolling_mask != 0) ? job.version_rolling_mask : 0x1fffe000;
    if (((share.getVersion() ^ job.version) & ~version_mask) != 0) {
        return reject(stratum::capnp::ShareStatus::INVALID_VERSION, "invalid-version-mask");
    }

    uint32_t now = static_cast<uint32_t>(std::time(nullptr));
    if (share.getNtime() < job.ntime) {
        return reject(stratum::capnp::ShareStatus::INVALID_TIME, "time-too-old",
                      "ntime=" + std::to_string(share.getNtime()) + " min=" + std::to_string(job.ntime));
    }
    if (share.getNtime() > now + 7200) {
        return reject(stratum::capnp::ShareStatus::INVALID_TIME, "time-too-new",
                      "ntime=" + std::to_string(share.getNtime()) + " max=" + std::to_string(now + 7200));
    }

    // 3. Extract and Validate Miner Payout Outputs (Defensive Node Shielding)
    uint16_t miner_vout_count = share.getMinerVoutCount();
    auto miner_vouts_capnp = share.getMinerVouts();
    std::span<const uint8_t> miner_vouts(reinterpret_cast<const uint8_t*>(miner_vouts_capnp.begin()), miner_vouts_capnp.size());

    if (miner_vout_count == 0 && !miner_vouts.empty()) {
        return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "unexpected-miner-vouts",
                      "minerVoutCount is 0 but minerVouts is non-empty");
    }

    uint64_t payout_total_sats = 0;
    size_t offset = 0;
    for (uint16_t i = 0; i < miner_vout_count; ++i) {
        if (offset + 9 > miner_vouts.size()) {
            return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "malformed-payout-output",
                          "offset=" + std::to_string(offset) + " >= size=" + std::to_string(miner_vouts.size()));
        }
        uint64_t n_val = 0;
        for (size_t b = 0; b < 8; ++b) {
            n_val |= static_cast<uint64_t>(miner_vouts[offset + b]) << (8 * b);
        }
        payout_total_sats += n_val;
        offset += 8;

        uint64_t spk_len = 0;
        size_t cs_len = 0;
        if (!read_compact_size(miner_vouts.subspan(offset), spk_len, cs_len)) {
            return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "malformed-payout-script");
        }
        offset += cs_len;
        if (spk_len == 0) {
            return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "script0-prohibited", "zero-length scriptPubKey");
        }
        if (offset + spk_len > miner_vouts.size()) {
            return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "payout-output-size-mismatch");
        }
        offset += spk_len;
    }
    if (offset != miner_vouts.size()) {
        return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "payout-output-size-mismatch",
                      "consumed=" + std::to_string(offset) + " total=" + std::to_string(miner_vouts.size()));
    }

    uint64_t unallocated_reward = static_cast<uint64_t>(job.block_reward_remaining > 0 ? job.block_reward_remaining : 0);
    if (payout_total_sats > unallocated_reward) {
        return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "reward-overclaim",
                      "claimed=" + std::to_string(payout_total_sats) + " available=" + std::to_string(unallocated_reward) + " sats");
    }
    if (m_disallow_unallocated_funds && payout_total_sats < unallocated_reward) {
        return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "unallocated-funds-prohibited",
                      "claimed=" + std::to_string(payout_total_sats) + " available=" + std::to_string(unallocated_reward) + " sats");
    }
    out.payout_total_sats = payout_total_sats;

    // 4. Construct Candidate Legacy Coinbase, Verify BIP 141 Weight, and Compute Merkle Root
    auto legacy_cb = assemble_legacy_coinbase(
        job.coinbase_version,
        job.script_sig_head,
        worker_nonce,
        graffiti,
        job.script_sig_tail,
        miner_vouts,
        miner_vout_count,
        job.template_vouts,
        job.template_vout_count,
        job.coinbase_sequence,
        job.coinbase_lock_time
    );

    size_t miner_additions_bytes = 4 + graffiti.size() + miner_vouts.size();
    size_t miner_additions_wu = miner_additions_bytes * 4;
    uint32_t effective_budget = job.coinbase_weight_budget;
    if (miner_additions_wu > effective_budget) {
        return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "coinbase-weight-exceeded",
                      "additions_weight=" + std::to_string(miner_additions_wu) + " budget=" + std::to_string(effective_budget));
    }

    uint32_t effective_max_cb_weight = (job.max_coinbase_weight > 0) ? job.max_coinbase_weight : 8000;
    size_t cb_weight = compute_coinbase_weight(legacy_cb.size(), job.witness_reserved);
    if (cb_weight > effective_max_cb_weight) {
        return reject(stratum::capnp::ShareStatus::INVALID_COINBASE, "coinbase-weight-exceeded",
                      "weight=" + std::to_string(cb_weight) + " max=" + std::to_string(effective_max_cb_weight));
    }

    auto cb_txid = sha256d(legacy_cb);
    auto merkle_root = fold_merkle_root(cb_txid, job.merkle_path);

    // 5. Assemble 80-Byte Block Header and Verify SHA-256d Proof-of-Work
    out.header = assemble_block_header(
        share.getVersion(),
        job.prev_hash,
        merkle_root,
        share.getNtime(),
        job.nbits,
        share.getNonce()
    );
    out.header_hash = sha256d(out.header);
    out.net_target = target_from_nbits(job.nbits);

    bool meets_worker = false;
    if (vardiff && vardiff_state) {
        meets_worker = vardiff->checkShareTarget(*vardiff_state, out.header_hash, out.net_target);
    } else {
        meets_worker = check_target(out.header_hash, session_target);
    }
    out.meets_network = check_target(out.header_hash, out.net_target);
    out.share_diff = difficulty_from_target(out.header_hash);
    out.target_diff = (vardiff && vardiff_state) ? vardiff_state->current_difficulty : difficulty_from_target(session_target);

    if (!meets_worker && !out.meets_network) {
        double net_diff = difficulty_from_target(out.net_target);
        double pow_cutoff = (net_diff < 1.0 && net_diff > 0.0)
            ? std::min(m_min_difficulty, net_diff * 0.1)
            : m_min_difficulty;
        if (out.share_diff < pow_cutoff) {
            return reject(stratum::capnp::ShareStatus::LOW_DIFFICULTY, "pow-failure",
                          "share_diff=" + format_difficulty(out.share_diff) + " < " + format_difficulty(pow_cutoff) + " cut-off");
        }
        return reject(stratum::capnp::ShareStatus::LOW_DIFFICULTY, "low-difficulty",
                      "share_diff=" + format_difficulty(out.share_diff) + " < target=" + format_difficulty(out.target_diff));
    }

    uint64_t effective_max_hashrate = (max_hashrate_override > 0) ? max_hashrate_override : m_max_hashrate;
    if (effective_max_hashrate > 0 && vardiff && vardiff_state) {
        double current_rate = vardiff->getEstimatedHashrate(*vardiff_state);
        if (current_rate > static_cast<double>(effective_max_hashrate) * 1.30 && vardiff_state->total_shares_accepted >= 4) {
            return reject(stratum::capnp::ShareStatus::OTHER_ERROR, "hashrate-exceeds-pool-cap",
                          "estimated_rate=" + format_hashrate(current_rate) +
                          " > cap=" + format_hashrate(static_cast<double>(effective_max_hashrate)));
        }
    }

    // 6. Per-Tip Duplicate Share Detection
    {
        std::string hash_key(reinterpret_cast<const char*>(out.header_hash.data()), out.header_hash.size());
        std::lock_guard<std::mutex> lock(m_mutex);
        if (job.prev_hash == m_active_tip_prev_hash) {
            auto [_, inserted] = m_seen_share_hashes.insert(std::move(hash_key));
            if (!inserted) {
                return reject(stratum::capnp::ShareStatus::DUPLICATE_SHARE, "duplicate", "duplicate header hash");
            }
        }
    }

    out.extended_cb = assemble_extended_coinbase(
        job.coinbase_version,
        job.script_sig_head,
        worker_nonce,
        graffiti,
        job.script_sig_tail,
        miner_vouts,
        miner_vout_count,
        job.template_vouts,
        job.template_vout_count,
        job.witness_reserved,
        job.coinbase_sequence,
        job.coinbase_lock_time
    );

    out.status = stratum::capnp::ShareStatus::ACCEPTED;
    out.reason = out.meets_network ? "block-accepted" : "valid";
    return out;
}

StratumServer::StratumServer(uint16_t port)
    : m_port(port), m_vardiff(std::make_shared<VardiffEngine>()) {
    // Default network target (regtest/fallback)
    m_network_target = target_from_nbits(0x207fffff);
}

StratumServer::~StratumServer() = default;

void StratumServer::setNetworkTarget(std::array<uint8_t, 32> net_target) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_network_target = net_target;
}

std::array<uint8_t, 32> StratumServer::getNetworkTarget() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_network_target;
}

void StratumServer::setVardiffEngine(std::shared_ptr<VardiffEngine> engine) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_vardiff = std::move(engine);
}

std::shared_ptr<VardiffEngine> StratumServer::getVardiffEngine() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_vardiff;
}

void StratumServer::setValidator(std::shared_ptr<StratumValidator> validator) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_validator = std::move(validator);
}

std::shared_ptr<StratumValidator> StratumServer::getValidator() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_validator;
}

kj::Promise<void> StratumServer::writeFrame(kj::AsyncOutputStream& stream, const void* data, size_t size) {
    uint32_t len_be = htonl(static_cast<uint32_t>(size));
    auto buffer = kj::heapArray<uint8_t>(4 + size);
    std::memcpy(buffer.begin(), &len_be, 4);
    std::memcpy(buffer.begin() + 4, data, size);

    auto slice = buffer.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

kj::Promise<void> StratumServer::writeFrame(kj::AsyncOutputStream& stream, capnp::MessageBuilder& msg) {
    auto words = capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    return writeFrame(stream, bytes.begin(), bytes.size());
}

kj::Promise<void> StratumServer::acceptSession(kj::Own<kj::AsyncIoStream> stream) {
    int one = 1;
    try {
        stream->setsockopt(IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    } catch (...) {
        // Ignored for non-socket streams (e.g. in-memory test pipes)
    }
    KJ_IF_MAYBE(fd, stream->getFd()) {
        ::setsockopt(*fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        int keepalive = 1;
        ::setsockopt(*fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
#ifdef TCP_KEEPIDLE
        int idle = 60;
        ::setsockopt(*fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
        int intvl = 10;
        ::setsockopt(*fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
#endif
#ifdef TCP_KEEPCNT
        int cnt = 3;
        ::setsockopt(*fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
#ifdef TCP_USER_TIMEOUT
        unsigned int utimeout = 30000; // 30s
        ::setsockopt(*fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &utimeout, sizeof(utimeout));
#endif
    }

    uint64_t client_num = s_next_client_id.fetch_add(1);
    auto session = std::make_shared<ClientSession>();
    session->session_id = static_cast<uint32_t>(client_num);
    if (auto alloc = m_slicer.allocate()) {
        session->prefix_alloc = *alloc;
        session->worker_prefix = alloc->worker_prefix;
    } else {
        session->worker_prefix = 0;
    }

    std::array<uint8_t, 32> net_target;
    std::shared_ptr<VardiffEngine> vardiff;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        net_target = m_network_target;
        vardiff = m_vardiff;
    }
    if (vardiff) {
        session->vardiff_state = vardiff->initSession(session->session_id, 0.0f, net_target);
        session->target = session->vardiff_state.current_target;
    } else {
        session->target = target_from_nbits(0x207fffff);
    }

    uint32_t sid = session->session_id;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions[sid] = session;
    }

    return handleConnection(kj::mv(stream), sid);
}

kj::Promise<void> StratumServer::handleConnection(kj::Own<kj::AsyncIoStream> stream, uint32_t session_id) {
    std::shared_ptr<ClientSession> session;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(session_id);
        if (it == m_sessions.end()) {
            return kj::READY_NOW;
        }
        session = it->second;
    }
    session->stream = stream.get();

    struct ConnectionState {
        kj::Own<kj::AsyncIoStream> stream;
        uint32_t session_id;
        std::shared_ptr<ClientSession> session;
        StratumServer* server;
        uint8_t len_buf[4];

        kj::Promise<void> loop() {
            // 1. Read 4-byte big-endian length prefix with inactivity / handshake timeout
            auto timer = server->getTimer();
            auto timeout = session->registered ? (server->getInactivityTimeout() * kj::SECONDS) : (30 * kj::SECONDS);

            auto readLenPromise = readExact(*stream, len_buf, 4);
            auto waitPromise = (timer != nullptr) ? timer->timeoutAfter(timeout, kj::mv(readLenPromise)) : kj::mv(readLenPromise);

            return waitPromise.then([this]() mutable -> kj::Promise<void> {
                uint32_t length = ntohl(*reinterpret_cast<uint32_t*>(len_buf));
                if (length == 0 || length > MAX_FRAME_SIZE || length % sizeof(capnp::word) != 0) {
                    return KJ_EXCEPTION(FAILED, "Invalid frame length");
                }

                // 2. Read unpacked Cap'n Proto message body
                size_t word_count = length / sizeof(capnp::word);
                auto words = kj::heapArray<capnp::word>(word_count);
                auto byte_ptr = reinterpret_cast<uint8_t*>(words.begin());

                return readExact(*stream, byte_ptr, length).then([this, words = kj::mv(words)]() mutable -> kj::Promise<void> {
                    return server->dispatchMessage(*stream, session, words.asPtr()).then([this]() {
                        return loop();
                    });
                });
            });
        }
    };

    auto state = kj::heap<ConnectionState>(ConnectionState{kj::mv(stream), session_id, session, this, {0, 0, 0, 0}});
    auto promise = state->loop();
    return promise.then([this, session, session_id]() {
        SL_LOG_INFO("[CLIENT DISCONNECT] Session ID=" << session_id);
        session->stream = nullptr;
        if (session->prefix_alloc) {
            m_slicer.release(*session->prefix_alloc);
            session->prefix_alloc.reset();
        }
        if (m_disconnect_callback) {
            m_disconnect_callback(session_id);
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    }).catch_([this, session, session_id](kj::Exception&& e) {
        SL_LOG_INFO("[CLIENT DISCONNECT] Session ID=" << session_id << " (" << e.getDescription().cStr() << ")");
        session->stream = nullptr;
        if (session->prefix_alloc) {
            m_slicer.release(*session->prefix_alloc);
            session->prefix_alloc.reset();
        }
        if (m_disconnect_callback) {
            m_disconnect_callback(session_id);
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.erase(session_id);
    }).attach(kj::mv(state));
}

kj::Promise<void> StratumServer::dispatchMessage(
    kj::AsyncIoStream& stream,
    std::shared_ptr<ClientSession> session,
    kj::ArrayPtr<const capnp::word> words) {

    try {
        capnp::FlatArrayMessageReader reader(words);
        auto stratum_msg = reader.getRoot<stratum::capnp::StratumMessage>();

        switch (stratum_msg.which()) {
            case stratum::capnp::StratumMessage::REGISTER_REQUEST:
                return handleRegister(stream, session, stratum_msg.getRegisterRequest());
            case stratum::capnp::StratumMessage::SUBMIT_SHARE:
                return handleSubmitShare(stream, session, stratum_msg.getSubmitShare());
            default:
                // Ignore unhandled messages for forward compatibility
                return kj::READY_NOW;
        }
    } catch (const kj::Exception& e) {
        return KJ_EXCEPTION(FAILED, "Malformed Cap'n Proto frame");
    }
}

kj::Promise<void> StratumServer::handleRegister(
    kj::AsyncIoStream& stream,
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::RegisterRequest::Reader& req) {

    if (session->registered) {
        SL_LOG_WARN("[CLIENT REGISTER] Ignoring duplicate registration for session ID=" << session->session_id);
        return kj::READY_NOW;
    }

    std::string user_id = req.getUserIdentity().cStr();
    if (user_id.size() > 64) user_id.resize(64);
    session->user_identity = std::move(user_id);

    session->nominal_hash_rate = req.getNominalHashRate();

    std::string agent = req.getUserAgent().cStr();
    if (agent.size() > 128) agent.resize(128);
    session->user_agent = std::move(agent);

    // Enforce configured pool hashrate cap
    if (m_max_hashrate > 0 && session->nominal_hash_rate > m_max_hashrate) {
        SL_LOG_WARN("[CLIENT REGISTER REJECT] Session ID=" << session->session_id
                    << " user=" << session->user_identity
                    << " nominal hashrate " << format_hashrate(static_cast<double>(session->nominal_hash_rate))
                    << " exceeds pool cap " << format_hashrate(static_cast<double>(m_max_hashrate)));
        capnp::MallocMessageBuilder msg;
        auto root = msg.initRoot<stratum::capnp::StratumMessage>();
        auto resp = root.initRegisterResponse();
        resp.setStatus(stratum::capnp::RegisterStatus::REJECTED);
        resp.setServerAgent("stratum-locald/0.1.0");
        resp.setNetworkMagic(m_network_magic);
        resp.setRejectReason("nominal-hashrate-exceeds-pool-cap");
        return writeFrame(stream, msg);
    }

    session->registered = true;

    std::array<uint8_t, 32> net_target;
    std::shared_ptr<VardiffEngine> vardiff;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        net_target = m_network_target;
        vardiff = m_vardiff;
    }
    if (vardiff) {
        session->vardiff_state = vardiff->initSession(session->session_id, session->nominal_hash_rate, net_target);
        session->target = session->vardiff_state.current_target;
    }

    if (m_register_callback) {
        m_register_callback(session, req);
    }

    SL_LOG_INFO("[CLIENT REGISTER] ID=" << session->session_id
                << " user=" << session->user_identity
                << " nominal=" << format_hashrate(static_cast<double>(session->nominal_hash_rate))
                << " agent=" << session->user_agent
                << " initial_diff=" << format_difficulty(vardiff ? session->vardiff_state.current_difficulty : 1.0));

    // 1. Construct RegisterResponse conforming to bip-stratum-local
    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initRegisterResponse();

    resp.setStatus(stratum::capnp::RegisterStatus::ACCEPTED);
    resp.setServerAgent("stratum-locald/0.1.0");
    resp.setNetworkMagic(m_network_magic);
    resp.setWorkerPrefix(session->worker_prefix);
    resp.setRejectReason("");

    // 2. Construct initial SetTarget frame
    capnp::MallocMessageBuilder target_msg;
    auto target_root = target_msg.initRoot<stratum::capnp::StratumMessage>();
    auto set_target = target_root.initSetTarget();
    set_target.setTarget(capnp::Data::Reader(session->target.data(), session->target.size()));

    auto resp_words = capnp::messageToFlatArray(msg);
    auto resp_bytes = resp_words.asBytes();
    auto target_words = capnp::messageToFlatArray(target_msg);
    auto target_bytes = target_words.asBytes();

    // 3. Deliver cached candidate template immediately upon registration
    // Coalesce RegisterResponse, SetTarget, and MiningJob frames into a single TCP write
    std::vector<uint8_t> current_job;
    if (m_custom_job_provider) {
        current_job = m_custom_job_provider(*session);
    } else {
        std::lock_guard<std::mutex> lock(m_mutex);
        current_job = m_current_job;
    }

    size_t total_len = (4 + resp_bytes.size()) + (4 + target_bytes.size())
                     + (current_job.empty() ? 0 : (4 + current_job.size()));
    auto buffer = kj::heapArray<uint8_t>(total_len);
    uint8_t* ptr = buffer.begin();

    uint32_t resp_len_be = htonl(static_cast<uint32_t>(resp_bytes.size()));
    std::memcpy(ptr, &resp_len_be, 4);
    ptr += 4;
    std::memcpy(ptr, resp_bytes.begin(), resp_bytes.size());
    ptr += resp_bytes.size();

    uint32_t target_len_be = htonl(static_cast<uint32_t>(target_bytes.size()));
    std::memcpy(ptr, &target_len_be, 4);
    ptr += 4;
    std::memcpy(ptr, target_bytes.begin(), target_bytes.size());
    ptr += target_bytes.size();

    if (!current_job.empty()) {
        uint32_t job_len_be = htonl(static_cast<uint32_t>(current_job.size()));
        std::memcpy(ptr, &job_len_be, 4);
        ptr += 4;
        std::memcpy(ptr, current_job.data(), current_job.size());
    }

    auto slice = buffer.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

kj::Promise<void> StratumServer::handleSubmitShare(
    kj::AsyncIoStream& stream,
    std::shared_ptr<ClientSession> session,
    const stratum::capnp::SubmitShare::Reader& share) {

    uint64_t prev_accepted = session ? session->vardiff_state.total_shares_accepted : 0;
    uint64_t prev_rejected = session ? session->vardiff_state.total_shares_rejected : 0;

    auto apply_vardiff = [this, session, prev_accepted, prev_rejected](
        ShareResult& result,
        std::optional<std::array<uint8_t, 32>> override_net_target = std::nullopt) {

        if (!session) return;
        std::shared_ptr<VardiffEngine> vardiff;
        std::array<uint8_t, 32> net_target;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            vardiff = m_vardiff;
            net_target = override_net_target.value_or(m_network_target);
        }
        if (!vardiff) return;

        // Only evaluate if the callback did not already update vardiff_state directly
        if (result.status == stratum::capnp::ShareStatus::ACCEPTED) {
            if (session->vardiff_state.total_shares_accepted == prev_accepted && !result.new_target.has_value()) {
                result.new_target = vardiff->recordShare(session->vardiff_state, net_target);
                if (result.new_target.has_value()) {
                    session->target = *result.new_target;
                    SL_LOG_DEBUG("[VARDIFF] Worker " << session->user_identity << " (session " << session->session_id
                                 << ") retargeted to diff " << format_difficulty(session->vardiff_state.current_difficulty));
                }
            }
        } else {
            if (session->vardiff_state.total_shares_rejected == prev_rejected) {
                vardiff->recordRejectedShare(session->vardiff_state);
            }
        }
    };

    if (m_async_share_callback) {
        return m_async_share_callback(share, session).then([this, &stream, apply_vardiff, share_id = share.getShareId(), job_id = share.getJobId()](ShareResult result) mutable {
            apply_vardiff(result);
            if (result.new_target.has_value()) {
                capnp::MallocMessageBuilder target_msg;
                auto root = target_msg.initRoot<stratum::capnp::StratumMessage>();
                auto set_target = root.initSetTarget();
                set_target.setTarget(capnp::Data::Reader(result.new_target->data(), result.new_target->size()));

                return writeFrame(stream, target_msg).then([this, &stream, share_id, job_id, result]() {
                    capnp::MallocMessageBuilder resp_msg;
                    auto root = resp_msg.initRoot<stratum::capnp::StratumMessage>();
                    auto resp = root.initShareResponse();
                    resp.setShareId(share_id);
                    resp.setJobId(job_id);
                    resp.setStatus(result.status);
                    resp.setBlockFound(result.block_found);
                    resp.setReason(result.reason);
                    return writeFrame(stream, resp_msg);
                });
            }

            capnp::MallocMessageBuilder msg;
            auto root = msg.initRoot<stratum::capnp::StratumMessage>();
            auto resp = root.initShareResponse();
            resp.setShareId(share_id);
            resp.setJobId(job_id);
            resp.setStatus(result.status);
            resp.setBlockFound(result.block_found);
            resp.setReason(result.reason);
            return writeFrame(stream, msg);
        });
    }

    std::shared_ptr<StratumValidator> validator;
    std::shared_ptr<VardiffEngine> vardiff;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        validator = m_validator;
        vardiff = m_vardiff;
    }

    ShareResult result{stratum::capnp::ShareStatus::ACCEPTED, "valid", false, std::nullopt};
    std::optional<std::array<uint8_t, 32>> validated_net_target;

    if (validator && validator->isEnabled()) {
        if (!session) {
            SL_LOG_WARN("[SHARE REJECT] #" << static_cast<unsigned int>(share.getShareId()) << " invalid session");
            result = {stratum::capnp::ShareStatus::OTHER_ERROR, "invalid-session", false, std::nullopt};
            validator->recordRejectedShare();
        } else {
            auto val = validator->validateShare(
                share,
                session->worker_prefix,
                session->target,
                &session->vardiff_state,
                vardiff,
                m_max_hashrate);
            if (val.status != stratum::capnp::ShareStatus::ACCEPTED) {
                validator->recordRejectedShare();
                StratumValidator::logShareReject(share.getShareId(), session->user_identity, val.reason, val.detail);
                result = {val.status, val.reason, false, std::nullopt};
                apply_vardiff(result);
            } else {
                validated_net_target = val.net_target;
                if (m_validated_share_callback) {
                    result = m_validated_share_callback(share, session, val);
                } else if (m_share_callback) {
                    result = m_share_callback(share, session);
                } else {
                    result = {val.status, val.reason, val.meets_network, std::nullopt};
                }

                if (result.status != stratum::capnp::ShareStatus::ACCEPTED) {
                    validator->recordRejectedShare();
                    apply_vardiff(result);
                } else {
                    validator->recordAcceptedShare();
                    apply_vardiff(result, validated_net_target);
                }
            }
        }
    } else {
        if (m_share_callback) {
            result = m_share_callback(share, session);
        }
        apply_vardiff(result);
    }

    if (result.new_target.has_value()) {
        capnp::MallocMessageBuilder target_msg;
        auto root = target_msg.initRoot<stratum::capnp::StratumMessage>();
        auto set_target = root.initSetTarget();
        set_target.setTarget(capnp::Data::Reader(result.new_target->data(), result.new_target->size()));

        return writeFrame(stream, target_msg).then([this, &stream, share_id = share.getShareId(), job_id = share.getJobId(), result]() {
            capnp::MallocMessageBuilder resp_msg;
            auto root = resp_msg.initRoot<stratum::capnp::StratumMessage>();
            auto resp = root.initShareResponse();
            resp.setShareId(share_id);
            resp.setJobId(job_id);
            resp.setStatus(result.status);
            resp.setBlockFound(result.block_found);
            resp.setReason(result.reason);
            return writeFrame(stream, resp_msg);
        });
    }

    capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto resp = root.initShareResponse();

    resp.setShareId(share.getShareId());
    resp.setJobId(share.getJobId());
    resp.setStatus(result.status);
    resp.setBlockFound(result.block_found);
    resp.setReason(result.reason);

    return writeFrame(stream, msg);
}

void StratumServer::setCurrentJob(std::vector<uint8_t> job_bytes) {
    if (job_bytes.size() > MAX_MINING_JOB_SIZE) {
        SL_LOG_ERROR("Refusing to set MiningJob: payload exceeds 16 KiB ceiling (" << job_bytes.size() << " bytes)");
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = std::move(job_bytes);
}

std::vector<uint8_t> StratumServer::getCurrentJob() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current_job;
}

void StratumServer::queueBroadcast(std::vector<uint8_t> job_bytes) {
    if (job_bytes.size() > MAX_MINING_JOB_SIZE) {
        SL_LOG_ERROR("Refusing to broadcast MiningJob: payload exceeds 16 KiB ceiling (" << job_bytes.size() << " bytes)");
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_current_job = job_bytes;
    m_pending_broadcasts.push_back(std::move(job_bytes));
}

void StratumServer::processPendingBroadcasts() {
    std::vector<std::vector<uint8_t>> pending;
    std::vector<std::shared_ptr<ClientSession>> sessions_snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pending_broadcasts.empty()) return;
        pending = std::move(m_pending_broadcasts);
        m_pending_broadcasts.clear();

        sessions_snapshot.reserve(m_sessions.size());
        for (const auto& [sid, session] : m_sessions) {
            if (session->stream != nullptr) {
                sessions_snapshot.push_back(session);
            }
        }
    }

    for (const auto& job : pending) {
        // 1. Pre-frame the job ONCE: [4-byte BE length] || [job payload]
        // Eliminates N separate heap allocations and memcpys for N connected miners.
        uint32_t len_be = htonl(static_cast<uint32_t>(job.size()));
        std::vector<uint8_t> frame_buf(4 + job.size());
        std::memcpy(frame_buf.data(), &len_be, 4);
        std::memcpy(frame_buf.data() + 4, job.data(), job.size());
        auto frame = std::make_shared<const std::vector<uint8_t>>(std::move(frame_buf));

        // 2. Dispatch unicast writes outside m_mutex.
        // Each write promise attaches a copy of the shared_ptr, keeping the single buffer alive.
        for (const auto& session : sessions_snapshot) {
            if (session->stream != nullptr) {
                auto frame_ref = frame;
                session->stream->write(frame->data(), frame->size())
                    .attach(kj::mv(frame_ref))
                    .detach([](kj::Exception&&) {});
            }
        }
    }
}

size_t StratumServer::activeClientCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessions.size();
}

StratumServer::MiningStats StratumServer::getMiningStats() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    MiningStats stats;
    stats.active_workers = m_sessions.size();
    for (const auto& [sid, session] : m_sessions) {
        (void)sid;
        if (m_vardiff) {
            stats.estimated_hashrate_h_s += m_vardiff->getEstimatedHashrate(session->vardiff_state);
        } else if (session->nominal_hash_rate > 0) {
            stats.estimated_hashrate_h_s += static_cast<double>(session->nominal_hash_rate);
        }
    }
    return stats;
}

std::string StratumServer::generatePrometheusMetrics() const {
    size_t count = activeClientCount();
    std::ostringstream oss;
    oss << "# HELP stratum_local_connected_clients Number of active connected TCP miners\n"
        << "# TYPE stratum_local_connected_clients gauge\n"
        << "stratum_local_connected_clients " << count << "\n";
    return oss.str();
}

kj::Own<kj::ConnectionReceiver> create_reuseport_listener(
    kj::LowLevelAsyncIoProvider& low_level,
    const std::string& bind_address,
    uint16_t port
) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    std::string port_str = std::to_string(port);
    const char* node = (bind_address.empty() || bind_address == "0.0.0.0") ? nullptr : bind_address.c_str();
    struct addrinfo* res = nullptr;
    int rc = ::getaddrinfo(node, port_str.c_str(), &hints, &res);
    if (rc != 0) {
        throw std::runtime_error("getaddrinfo failed for " + bind_address + ":" + port_str + ": " + gai_strerror(rc));
    }

    int listen_fd = -1;
    for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
        int fd = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, p->ai_protocol);
        if (fd < 0) continue;

        int opt = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif
        if (::bind(fd, p->ai_addr, p->ai_addrlen) == 0) {
            if (::listen(fd, 4096) == 0) {
                listen_fd = fd;
                break;
            }
        }
        ::close(fd);
    }
    ::freeaddrinfo(res);

    if (listen_fd < 0) {
        throw std::runtime_error("Failed to bind and listen on " + bind_address + ":" + port_str + ": " + strerror(errno));
    }

    return low_level.wrapListenSocketFd(kj::AutoCloseFd(listen_fd));
}

void StratumServer::broadcastToFilter(
    const std::vector<uint8_t>& job_bytes,
    std::function<bool(const ClientSession&)> filter) {

    if (job_bytes.empty()) return;

    std::vector<std::shared_ptr<ClientSession>> targets;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [sid, session] : m_sessions) {
            if (session && filter(*session)) {
                targets.push_back(session);
            }
        }
    }

    if (targets.empty()) return;

    uint32_t len_be = htonl(static_cast<uint32_t>(job_bytes.size()));
    std::vector<uint8_t> frame_buf(4 + job_bytes.size());
    std::memcpy(frame_buf.data(), &len_be, 4);
    std::memcpy(frame_buf.data() + 4, job_bytes.data(), job_bytes.size());
    auto frame = std::make_shared<const std::vector<uint8_t>>(std::move(frame_buf));

    for (const auto& session : targets) {
        if (session->stream != nullptr) {
            auto frame_ref = frame;
            session->stream->write(frame->data(), frame->size())
                .attach(kj::mv(frame_ref))
                .detach([](kj::Exception&&) {});
        }
    }
}

void StratumServer::disconnectAllSessions() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [id, sess] : m_sessions) {
        if (sess && sess->stream) {
            KJ_IF_MAYBE(fd, sess->stream->getFd()) {
                ::shutdown(*fd, SHUT_RDWR);
            }
        }
    }
}

} // namespace stratum_local
