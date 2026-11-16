#include "stratum-local/stratum_intermediary.h"
#include "stratum-local/logging.h"

#include <chrono>
#include <cstring>

namespace stratum_local {

std::unique_ptr<StratumTcpServer> create_intermediary_downstream_server(
    uint16_t port,
    const ServerInitOptions& init_opts,
    IntermediaryDownstreamCallbacks callbacks) {

    auto server = std::make_unique<StratumTcpServer>(port);
    init_stratum_server(*server, init_opts);

    if (callbacks.on_register) {
        server->setRegisterCallback(std::move(callbacks.on_register));
    }
    if (callbacks.on_get_job) {
        server->setCustomJobProvider(std::move(callbacks.on_get_job));
    }
    if (callbacks.on_disconnect) {
        server->setDisconnectCallback(std::move(callbacks.on_disconnect));
    }
    if (callbacks.on_share) {
        server->setAsyncShareCallback(std::move(callbacks.on_share));
    }
    return server;
}

kj::Promise<void> listen_intermediary_downstream(
    kj::AsyncIoContext& context,
    const Endpoint& listen_endpoint,
    kj::Own<kj::ConnectionReceiver>& receiver_slot,
    StratumTcpServer& server) {

    return listen_endpoint.listen(context)
        .then([listen_endpoint, &receiver_slot, &server](kj::Own<kj::ConnectionReceiver> receiver) {
            receiver_slot = kj::mv(receiver);
            SL_LOG_INFO("[NET] Listening: peer=" << listen_endpoint.to_string() << " role=downstream");
            return runServerAcceptLoop(*receiver_slot, server);
        });
}

void IntermediaryUpstreamPeer::applySetTarget(
    const stratum::capnp::SetTarget::Reader& st,
    std::string_view peer_name) {

    auto tgt = st.getTarget();
    if (tgt.size() == 32) {
        std::memcpy(upstream_target.data(), tgt.begin(), 32);
        has_upstream_target = true;
        SL_LOG_INFO("[UPSTREAM] " << peer_name << " set target: diff "
                    << format_difficulty(difficulty_from_target(upstream_target)));
    }
}

kj::Promise<void> IntermediaryUpstreamPeer::runMessageLoop(
    kj::AsyncIoStream& stream,
    std::string_view peer_name,
    const std::atomic<bool>& running,
    std::function<void(const stratum::capnp::StratumMessage::Reader&)> on_message) const {

    if (!running.load() || !isStreamOpen()) {
        return kj::READY_NOW;
    }

    return runFramedMessageLoop(
        stream,
        std::string(peer_name),
        [this, &running]() { return running.load() && isStreamOpen(); },
        std::move(on_message));
}

IntermediaryShareEvaluation evaluate_intermediary_share(
    const stratum::capnp::SubmitShare::Reader& share,
    const MiningJobData& downstream_job,
    ClientSession* session,
    const IntermediaryShareEvalOptions& opts) {

    IntermediaryShareEvaluation out;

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
    if (session != nullptr) {
        current_payout_hash = sha256(miner_vouts);
        if (session->lookupCachedPayout(current_payout_hash, miner_vout_count, miner_total_sats)) {
            payout_cached = (miner_total_sats <= downstream_job.unallocated_sats) &&
                            (opts.allow_unallocated || miner_total_sats == downstream_job.unallocated_sats);
        }
    }

    if (!payout_cached) {
        std::string reason;
        std::string detail;
        if (!validate_miner_vouts(miner_vouts, miner_vout_count, downstream_job.unallocated_sats,
                                  opts.allow_unallocated, opts.allow_non_standard_payouts,
                                  miner_total_sats, reason, detail)) {
            out.decision = IntermediaryShareDecision::REJECT;
            out.immediate_result.status = stratum::capnp::ShareStatus::REJECTED;
            out.immediate_result.reason = std::move(reason);
            out.immediate_result.block_found = false;
            return out;
        }
        if (session != nullptr) {
            session->recordCachedPayout(current_payout_hash, miner_vout_count, miner_total_sats);
        }
    }

    auto miner_extranonce_reader = share.getMinerExtranonce();
    std::span<const uint8_t> miner_extranonce(
        miner_extranonce_reader.begin(), miner_extranonce_reader.size());
    std::span<const uint8_t> session_extranonce = (session != nullptr)
        ? std::span<const uint8_t>(session->session_extranonce)
        : std::span<const uint8_t>();
    out.full_miner_extranonce = reconstruct_miner_extranonce(miner_extranonce, session_extranonce);

    // Closed jobs (parsed pool templates) carry the pool's exact scriptSig
    // length, and the pool rebuilds the coinbase from its own splice region.
    // Any byte beyond that length moves the pool's hash away from the one
    // computed here, so the reconstructed length must match exactly. Miner
    // graffiti only fits by covering extranonce bytes.
    size_t script_sig_len = downstream_job.script_sig_head.size()
                          + out.full_miner_extranonce.size()
                          + downstream_job.template_graffiti.size()
                          + miner_graffiti.size()
                          + downstream_job.script_sig_tail.size();
    if (downstream_job.script_sig_len == 0) {
        if (miner_graffiti.size() > downstream_job.graffiti_budget) {
            out.decision = IntermediaryShareDecision::REJECT;
            out.immediate_result.status = stratum::capnp::ShareStatus::REJECTED;
            out.immediate_result.reason = "graffiti-budget-exceeded";
            out.immediate_result.block_found = false;
            return out;
        }
        if (script_sig_len < 2 || script_sig_len > 100) {
            out.decision = IntermediaryShareDecision::REJECT;
            out.immediate_result.status = stratum::capnp::ShareStatus::REJECTED;
            out.immediate_result.reason = "invalid-scriptsig-length";
            out.immediate_result.block_found = false;
            return out;
        }
    } else if (script_sig_len != downstream_job.script_sig_len) {
        out.decision = IntermediaryShareDecision::REJECT;
        out.immediate_result.status = stratum::capnp::ShareStatus::REJECTED;
        out.immediate_result.reason = "invalid-scriptsig-length";
        out.immediate_result.block_found = false;
        return out;
    }

    out.resolved_version = share.getVersion() != 0 ? share.getVersion() : downstream_job.version;
    out.resolved_ntime = share.getNtime() != 0 ? share.getNtime() : downstream_job.ntime;

    out.pow = evaluate_share_pow(
        downstream_job.coinbase_version,
        downstream_job.script_sig_head,
        downstream_job.script_sig_tail,
        out.full_miner_extranonce,
        downstream_job.template_graffiti,
        miner_graffiti,
        miner_vouts,
        miner_vout_count,
        downstream_job.template_vouts,
        downstream_job.template_vout_count,
        downstream_job.coinbase_sequence,
        downstream_job.coinbase_lock_time,
        downstream_job.merkle_path,
        out.resolved_version,
        downstream_job.prev_hash,
        out.resolved_ntime,
        downstream_job.nbits,
        share.getNonce());

    auto cb_sigops_cost = compute_coinbase_sigop_cost(out.pow.legacy_coinbase);
    if (!cb_sigops_cost.has_value()) {
        out.decision = IntermediaryShareDecision::REJECT;
        out.immediate_result.status = stratum::capnp::ShareStatus::REJECTED;
        out.immediate_result.reason = "malformed-payout-output";
        out.immediate_result.block_found = false;
        return out;
    }
    uint32_t effective_max_sigops_cost = (downstream_job.max_coinbase_sigops_cost > 0)
        ? downstream_job.max_coinbase_sigops_cost
        : DEFAULT_COINBASE_SIGOPS_COST;
    if (*cb_sigops_cost > effective_max_sigops_cost) {
        out.decision = IntermediaryShareDecision::REJECT;
        out.immediate_result.status = stratum::capnp::ShareStatus::REJECTED;
        out.immediate_result.reason = "coinbase-sigops-exceeded";
        out.immediate_result.block_found = false;
        return out;
    }

    bool meets_worker = false;
    double effective_target_diff = (session != nullptr && session->vardiff_state.current_difficulty > 0.0)
        ? session->vardiff_state.current_difficulty
        : 1.0;

    if (session != nullptr) {
        auto now = std::chrono::steady_clock::now();
        if (check_target(out.pow.header_hash, session->vardiff_state.current_target)) {
            meets_worker = true;
            effective_target_diff = session->vardiff_state.current_difficulty;
        } else if (session->vardiff_state.previous_target_expiry != std::chrono::steady_clock::time_point{} &&
                   now < session->vardiff_state.previous_target_expiry &&
                   check_target(out.pow.header_hash, session->vardiff_state.previous_target)) {
            meets_worker = true;
            effective_target_diff = difficulty_from_target(session->vardiff_state.previous_target);
        } else if (check_target(out.pow.header_hash, session->target)) {
            meets_worker = true;
            effective_target_diff = difficulty_from_target(session->target);
        } else if (out.pow.block_found) {
            meets_worker = true;
            effective_target_diff = difficulty_from_target(out.pow.net_target);
        }
    }
    out.effective_target_diff = effective_target_diff;

    bool meets_upstream = out.pow.block_found ||
        !opts.has_upstream_target ||
        check_target(out.pow.header_hash, opts.upstream_target);

    if (!meets_upstream) {
        if (!meets_worker) {
            out.decision = IntermediaryShareDecision::REJECT;
            out.immediate_result.status = stratum::capnp::ShareStatus::REJECTED;
            out.immediate_result.reason = (out.pow.share_diff < 0.1) ? "pow-failure" : "low-difficulty";
            out.immediate_result.block_found = false;
            out.immediate_result.validated_diff = out.pow.share_diff;
            return out;
        }

        out.decision = IntermediaryShareDecision::ABSORB_LOCALLY;
        out.immediate_result.status = stratum::capnp::ShareStatus::ACCEPTED;
        out.immediate_result.reason = "";
        out.immediate_result.block_found = false;
        out.immediate_result.validated_diff = effective_target_diff;
        return out;
    }

    out.decision = IntermediaryShareDecision::FORWARD_UPSTREAM;
    return out;
}

void populate_forwarded_submit_share(
    capnp::MallocMessageBuilder& out_msg,
    uint8_t upstream_share_id,
    uint32_t upstream_job_id,
    const stratum::capnp::SubmitShare::Reader& downstream_share,
    uint32_t ntime,
    uint32_t version,
    std::span<const uint8_t> upstream_session_extranonce,
    std::span<const uint8_t> full_miner_extranonce,
    std::span<const uint8_t> extra_appended_vouts,
    uint16_t extra_appended_vout_count,
    std::span<const uint8_t> extra_miner_graffiti,
    uint32_t coinbase_weight_need) {

    std::vector<uint8_t> forwarded_extranonce;
    forwarded_extranonce.reserve(upstream_session_extranonce.size() + full_miner_extranonce.size());
    forwarded_extranonce.insert(forwarded_extranonce.end(),
                                upstream_session_extranonce.begin(),
                                upstream_session_extranonce.end());
    forwarded_extranonce.insert(forwarded_extranonce.end(),
                                full_miner_extranonce.begin(),
                                full_miner_extranonce.end());

    auto root = out_msg.initRoot<stratum::capnp::StratumMessage>();
    auto forwarded = root.initSubmitShare();
    forwarded.setShareId(upstream_share_id);
    forwarded.setJobId(upstream_job_id);
    forwarded.setNonce(downstream_share.getNonce());
    forwarded.setNtime(ntime);
    forwarded.setVersion(version);
    forwarded.setMinerExtranonce(
        capnp::Data::Reader(forwarded_extranonce.data(), forwarded_extranonce.size()));

    if (extra_miner_graffiti.empty()) {
        if (downstream_share.hasMinerGraffiti()) {
            forwarded.setMinerGraffiti(downstream_share.getMinerGraffiti());
        }
    } else {
        auto downstream_graf = downstream_share.getMinerGraffiti();
        std::vector<uint8_t> combined_graf;
        combined_graf.reserve(extra_miner_graffiti.size() + downstream_graf.size());
        combined_graf.insert(combined_graf.end(), extra_miner_graffiti.begin(), extra_miner_graffiti.end());
        combined_graf.insert(combined_graf.end(), downstream_graf.begin(), downstream_graf.end());
        forwarded.setMinerGraffiti(capnp::Data::Reader(combined_graf.data(), combined_graf.size()));
    }

    if (extra_appended_vout_count == 0 && extra_appended_vouts.empty()) {
        if (downstream_share.hasMinerVouts()) {
            forwarded.setMinerVouts(downstream_share.getMinerVouts());
            forwarded.setMinerVoutCount(downstream_share.getMinerVoutCount());
        }
    } else {
        auto miner_vouts = downstream_share.getMinerVouts();
        std::vector<uint8_t> combined_vouts;
        combined_vouts.reserve(miner_vouts.size() + extra_appended_vouts.size());
        combined_vouts.insert(combined_vouts.end(), miner_vouts.begin(), miner_vouts.end());
        combined_vouts.insert(combined_vouts.end(), extra_appended_vouts.begin(), extra_appended_vouts.end());
        uint16_t combined_count = static_cast<uint16_t>(
            downstream_share.getMinerVoutCount() + extra_appended_vout_count);
        forwarded.setMinerVoutCount(combined_count);
        forwarded.setMinerVouts(capnp::Data::Reader(combined_vouts.data(), combined_vouts.size()));
    }

    forwarded.setCoinbaseWeightNeed(coinbase_weight_need);
}

kj::Promise<StratumServer::ShareResult> forward_intermediary_share_upstream(
    IntermediaryUpstreamPeer& upstream_peer,
    UpstreamShareTracker& share_tracker,
    size_t upstream_idx,
    uint32_t upstream_job_id,
    const stratum::capnp::SubmitShare::Reader& downstream_share,
    const ClientSession* session,
    const IntermediaryShareEvaluation& eval,
    std::span<const uint8_t> extra_appended_vouts,
    uint16_t extra_appended_vout_count,
    std::span<const uint8_t> extra_miner_graffiti,
    uint32_t coinbase_weight_need) {

    const uint32_t combined_vout_count =
        static_cast<uint32_t>(downstream_share.getMinerVoutCount()) + extra_appended_vout_count;
    if (combined_vout_count > UINT16_MAX) {
        StratumServer::ShareResult result;
        result.status = stratum::capnp::ShareStatus::REJECTED;
        result.reason = "payout-output-size-mismatch";
        return kj::Promise<StratumServer::ShareResult>(result);
    }

    auto tracked = share_tracker.trackShare(
        upstream_idx,
        downstream_share.getShareId(),
        session != nullptr ? session->session_id : 0);
    if (!tracked.has_value()) {
        StratumServer::ShareResult result;
        result.status = stratum::capnp::ShareStatus::REJECTED;
        result.reason = "too-many-in-flight-shares";
        return kj::Promise<StratumServer::ShareResult>(result);
    }
    uint8_t upstream_share_id = tracked->upstream_share_id;

    // Pre-size Segment 0 so forwarded multi-payout SubmitShare frames stay single-segment.
    const size_t downstream_vout_bytes = downstream_share.hasMinerVouts()
        ? downstream_share.getMinerVouts().size() : 0;
    const size_t payload_bytes = downstream_vout_bytes
                               + extra_appended_vouts.size()
                               + upstream_peer.session_extranonce.size()
                               + eval.full_miner_extranonce.size()
                               + extra_miner_graffiti.size()
                               + 256;
    const uint32_t initial_words = static_cast<uint32_t>(
        std::max<size_t>(1024, (payload_bytes / sizeof(::capnp::word)) + 64));
    ::capnp::MallocMessageBuilder forward_msg(initial_words);
    populate_forwarded_submit_share(
        forward_msg,
        upstream_share_id,
        upstream_job_id,
        downstream_share,
        eval.resolved_ntime,
        eval.resolved_version,
        upstream_peer.session_extranonce,
        eval.full_miner_extranonce,
        extra_appended_vouts,
        extra_appended_vout_count,
        extra_miner_graffiti,
        coinbase_weight_need);

    upstream_peer.connection->enqueueFrame(
        forward_msg,
        [&share_tracker, upstream_idx, upstream_share_id]() {
            share_tracker.handleWriteFailure(upstream_idx, upstream_share_id);
        });

    double effective_target_diff = eval.effective_target_diff;
    bool local_block_found = eval.pow.block_found;
    return kj::mv(tracked->promise).then([effective_target_diff, local_block_found](StratumServer::ShareResult res) {
        if (res.status == stratum::capnp::ShareStatus::ACCEPTED) {
            if (res.validated_diff == 0.0) {
                res.validated_diff = effective_target_diff;
            }
            if (local_block_found) {
                res.block_found = true;
            }
        }
        return res;
    });
}

} // namespace stratum_local

