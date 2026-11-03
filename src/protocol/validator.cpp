#include "stratum-local/validator.h"
#include "stratum-local/tcp_server.h"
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
    ss << "[SHARE REJECT] share=" << static_cast<unsigned int>(share_id)
       << " worker=" << sanitize_log_field(user_identity)
       << " reason=" << reason;
    if (!detail.empty()) {
        ss << " (" << detail << ")";
    }
    if (should_warn) {
        SL_LOG_WARN(ss.str());
    } else {
        SL_LOG_DEBUG(ss.str() << " (suppressed flood)");
    }
}

ValidatedShare StratumValidator::validateShare(
    const stratum::capnp::SubmitShare::Reader& share,
    std::span<const uint8_t> session_extranonce,
    const std::array<uint8_t, 32>& session_target,
    const VardiffSessionState* vardiff_state,
    const std::shared_ptr<VardiffEngine>& vardiff,
    uint64_t max_hashrate_override,
    ClientSession* session) {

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
            return reject(stratum::capnp::ShareStatus::STALE, "stale-job", "job=" + std::to_string(job_id));
        }
        if (it->second.prev_hash != m_active_tip_prev_hash) {
            return reject(stratum::capnp::ShareStatus::STALE, "stale-prevhash", "job=" + std::to_string(job_id));
        }
        out.job = it->second;
    }
    const auto& job = out.job;

    // A job must declare 0 (Open Mode) or a consensus-valid exact length (2..100).
    if (job.script_sig_len == 1 || job.script_sig_len > 100) {
        return reject(stratum::capnp::ShareStatus::REJECTED, "invalid-scriptsig-length",
                      "job.scriptSigLen=" + std::to_string(job.script_sig_len) + " (must be 0 or 2..100)");
    }

    // 2. Miner Extranonce & Miner Graffiti Bounds
    auto en_capnp = share.getMinerExtranonce();
    std::span<const uint8_t> miner_extranonce(reinterpret_cast<const uint8_t*>(en_capnp.begin()), en_capnp.size());

    if (miner_extranonce.empty() || miner_extranonce.size() > MAX_MINER_EXTRANONCE_LEN) {
        return reject(stratum::capnp::ShareStatus::REJECTED, "invalid-extranonce-prefix",
                      "len=" + std::to_string(miner_extranonce.size()) + " (must be 1..16)");
    }

    // Verify session extranonce prefix (ensures search space partition)
    if (!session_extranonce.empty()) {
        if (miner_extranonce.size() < session_extranonce.size() ||
            !std::equal(session_extranonce.begin(), session_extranonce.end(), miner_extranonce.begin())) {
            return reject(stratum::capnp::ShareStatus::REJECTED, "invalid-extranonce-prefix");
        }
    }

    auto graffiti_capnp = share.getMinerGraffiti();
    std::span<const uint8_t> miner_graffiti(reinterpret_cast<const uint8_t*>(graffiti_capnp.begin()), graffiti_capnp.size());
    if (job.script_sig_len == 0 && miner_graffiti.size() > job.graffiti_budget) {
        return reject(stratum::capnp::ShareStatus::REJECTED, "graffiti-budget-exceeded",
                      "len=" + std::to_string(miner_graffiti.size()) + " budget=" + std::to_string(job.graffiti_budget));
    }

    size_t script_sig_len = job.script_sig_head.size()
                          + miner_extranonce.size()
                          + job.template_graffiti.size()
                          + miner_graffiti.size()
                          + job.script_sig_tail.size();

    if (job.script_sig_len == 0) {
        // Open Mode: dynamic scriptSig length bounded by consensus limits [2, 100]
        if (script_sig_len < 2 || script_sig_len > 100) {
            return reject(stratum::capnp::ShareStatus::REJECTED, "invalid-scriptsig-length",
                          "len=" + std::to_string(script_sig_len) + " (must be 2..100)");
        }
    } else {
        // Closed Mode: rigid scriptSig length enforced by upstream pool
        if (script_sig_len != job.script_sig_len) {
            return reject(stratum::capnp::ShareStatus::REJECTED, "invalid-scriptsig-length",
                          "len=" + std::to_string(script_sig_len) + " expected=" + std::to_string(job.script_sig_len));
        }
    }

    uint32_t version_mask = (job.version_rolling_mask != 0) ? job.version_rolling_mask : 0x1fffffe0;
    if (((share.getVersion() ^ job.version) & ~version_mask) != 0) {
        return reject(stratum::capnp::ShareStatus::REJECTED, "invalid-version-mask");
    }

    uint32_t now = static_cast<uint32_t>(std::time(nullptr));
    if (share.getNtime() < job.ntime) {
        return reject(stratum::capnp::ShareStatus::REJECTED, "time-too-old",
                      "ntime=" + std::to_string(share.getNtime()) + " min=" + std::to_string(job.ntime));
    }
    if (share.getNtime() > now + 7200) {
        return reject(stratum::capnp::ShareStatus::REJECTED, "time-too-new",
                      "ntime=" + std::to_string(share.getNtime()) + " max=" + std::to_string(now + 7200));
    }

    // 3. Extract and Validate Miner Payout Outputs (Defensive Node Shielding)
    uint16_t miner_vout_count = share.getMinerVoutCount();
    auto miner_vouts_capnp = share.getMinerVouts();
    std::span<const uint8_t> miner_vouts(reinterpret_cast<const uint8_t*>(miner_vouts_capnp.begin()), miner_vouts_capnp.size());
    uint64_t unallocated_reward = static_cast<uint64_t>(job.block_reward_remaining > 0 ? job.block_reward_remaining : 0);

    bool payout_cached = false;
    uint64_t payout_total_sats = 0;

    std::array<uint8_t, 32> current_payout_hash{};
    if (session) {
        current_payout_hash = sha256(miner_vouts);
        if (session->has_payout_hash && session->last_payout_count == miner_vout_count && session->last_payout_hash == current_payout_hash) {
            payout_total_sats = session->last_payout_total_sats;
            if (payout_total_sats > unallocated_reward) {
                return reject(stratum::capnp::ShareStatus::REJECTED, "reward-overclaim",
                              "claimed=" + std::to_string(payout_total_sats) + " available=" + std::to_string(unallocated_reward) + " sats");
            }
            if (!m_allow_unallocated && payout_total_sats < unallocated_reward) {
                return reject(stratum::capnp::ShareStatus::REJECTED, "unallocated-funds-prohibited",
                              "claimed=" + std::to_string(payout_total_sats) + " available=" + std::to_string(unallocated_reward) + " sats");
            }
            payout_cached = true;
        }
    }

    if (!payout_cached) {
        std::string err_reason;
        std::string err_detail;
        if (!validate_miner_vouts(miner_vouts, miner_vout_count, unallocated_reward,
                                 m_allow_unallocated, m_allow_non_standard_payouts,
                                 payout_total_sats, err_reason, err_detail)) {
            return reject(stratum::capnp::ShareStatus::REJECTED, err_reason, err_detail);
        }
        if (session) {
            session->last_payout_hash = current_payout_hash;
            session->last_payout_count = miner_vout_count;
            session->last_payout_total_sats = payout_total_sats;
            session->has_payout_hash = true;
        }
    }
    out.payout_total_sats = payout_total_sats;

    // 4. Construct Candidate Legacy Coinbase, Verify BIP 141 Weight, and Compute Merkle Root & PoW.
    // The coinbase is hashed either with duplicate scripts folded or with the
    // miner outputs plainly appended; whichever layout reaches a target wins.
    auto evaluate_variant = [&](bool merge) {
        return evaluate_share_pow(
            job.coinbase_version,
            job.script_sig_head,
            job.script_sig_tail,
            miner_extranonce,
            job.template_graffiti,
            miner_graffiti,
            miner_vouts,
            miner_vout_count,
            job.template_vouts,
            job.template_vout_count,
            job.coinbase_sequence,
            job.coinbase_lock_time,
            job.merkle_path,
            share.getVersion(),
            job.prev_hash,
            share.getNtime(),
            job.nbits,
            share.getNonce(),
            merge);
    };

    auto meets_target = [&](const ValidatedSharePoW& p, double& out_diff) {
        bool meets = false;
        if (vardiff && vardiff_state) {
            auto now = std::chrono::steady_clock::now();
            if (check_target(p.header_hash, vardiff_state->current_target)) {
                meets = true;
                out_diff = vardiff_state->current_difficulty;
            } else if (now < vardiff_state->previous_target_expiry &&
                       check_target(p.header_hash, vardiff_state->previous_target)) {
                meets = true;
                out_diff = difficulty_from_target(vardiff_state->previous_target);
            } else if (check_target(p.header_hash, p.net_target)) {
                meets = true;
                out_diff = difficulty_from_target(p.net_target);
            }
        } else {
            meets = check_target(p.header_hash, session_target);
            out_diff = difficulty_from_target(session_target);
        }
        return meets || check_target(p.header_hash, p.net_target);
    };

    auto pow = evaluate_variant(true);
    bool used_merge = true;
    double effective_target_diff = 1.0;
    bool meets_worker = meets_target(pow, effective_target_diff);
    if (!meets_worker && pow.merged_vout_bytes > 0) {
        auto appended = evaluate_variant(false);
        double appended_diff = 1.0;
        if (meets_target(appended, appended_diff)) {
            pow = std::move(appended);
            used_merge = false;
            meets_worker = true;
            effective_target_diff = appended_diff;
        }
    }

    // Outputs folded into a same-script template output no longer count as additions.
    size_t miner_additions_bytes = miner_extranonce.size() + miner_graffiti.size()
        + miner_vouts.size() - pow.merged_vout_bytes;
    size_t miner_additions_wu = miner_additions_bytes * 4;
    uint32_t effective_budget = job.coinbase_weight_budget;
    if (miner_additions_wu > effective_budget) {
        return reject(stratum::capnp::ShareStatus::REJECTED, "coinbase-weight-exceeded",
                      "additions_weight=" + std::to_string(miner_additions_wu) + " budget=" + std::to_string(effective_budget));
    }

    uint32_t effective_max_cb_weight = (job.max_coinbase_weight > 0) ? job.max_coinbase_weight : 8000;
    size_t cb_weight = compute_coinbase_weight(pow.legacy_coinbase.size(), job.witness_reserved);
    if (cb_weight > effective_max_cb_weight) {
        return reject(stratum::capnp::ShareStatus::REJECTED, "coinbase-weight-exceeded",
                      "weight=" + std::to_string(cb_weight) + " max=" + std::to_string(effective_max_cb_weight));
    }

    // 5. Assemble 80-Byte Block Header and Verify SHA-256d Proof-of-Work
    out.header = pow.header;
    out.header_hash = pow.header_hash;
    out.net_target = pow.net_target;

    out.meets_network = check_target(out.header_hash, out.net_target);
    out.share_diff = difficulty_from_target(out.header_hash);
    out.target_diff = effective_target_diff;

    if (!meets_worker && !out.meets_network) {
        double net_diff = difficulty_from_target(out.net_target);
        double pow_cutoff = (net_diff < 1.0 && net_diff > 0.0)
            ? std::min(m_min_difficulty, net_diff * 0.1)
            : m_min_difficulty;
        if (out.share_diff < pow_cutoff) {
            return reject(stratum::capnp::ShareStatus::REJECTED, "pow-failure",
                          "share_diff=" + format_difficulty(out.share_diff) + " < " + format_difficulty(pow_cutoff) + " cut-off");
        }
        return reject(stratum::capnp::ShareStatus::REJECTED, "low-difficulty",
                      "share_diff=" + format_difficulty(out.share_diff) + " < target=" + format_difficulty(out.target_diff));
    }

    uint64_t effective_max_hashrate = (max_hashrate_override > 0) ? max_hashrate_override : m_max_hashrate;
    if (effective_max_hashrate > 0 && vardiff && vardiff_state) {
        double current_rate = vardiff->getEstimatedHashrate(*vardiff_state);
        if (current_rate > static_cast<double>(effective_max_hashrate) * 1.30 && vardiff_state->total_shares_accepted >= 4) {
            return reject(stratum::capnp::ShareStatus::REJECTED, "hashrate-exceeds-pool-cap",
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
                return reject(stratum::capnp::ShareStatus::REJECTED, "duplicate", "duplicate header hash");
            }
        }
    }

    out.extended_cb = assemble_extended_coinbase(
        job.coinbase_version,
        job.script_sig_head,
        job.script_sig_tail,
        miner_extranonce,
        job.template_graffiti,
        miner_graffiti,
        miner_vouts,
        miner_vout_count,
        job.template_vouts,
        job.template_vout_count,
        job.witness_reserved,
        job.coinbase_sequence,
        job.coinbase_lock_time,
        nullptr,
        used_merge
    );

    out.status = stratum::capnp::ShareStatus::ACCEPTED;
    out.reason = "";
    return out;
}


} // namespace stratum_local
