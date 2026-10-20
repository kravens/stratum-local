#include "stratum-local/validator.h"
#include "stratum-local/common.h"
#include "stratum-local/prefix_slicer.h"
#include "stratum-local/logging.h"

#include <sstream>
#include <iomanip>
#include <ctime>

namespace stratum_local {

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

} // namespace stratum_local
