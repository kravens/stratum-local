#pragma once

#include "stratum-local/tcp_server.h"
#include "proto/stratum.capnp.h"

#include <kj/async.h>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <cstdint>
#include <string>

namespace stratum_local {

/**
 * Thread-safe upstream share request tracker and promise fulfiller.
 * Maps (upstream_index, upstream_share_id) to pending downstream promises,
 * fulfilling them upon receiving Upstream ShareResponse or rejecting on write error / disconnect.
 */
class UpstreamShareTracker {
public:
    struct PendingShareReq {
        uint8_t downstream_share_id{0};
        uint32_t session_id{0};
        uint32_t upstream_job_id{0};
        kj::Own<kj::PromiseFulfiller<StratumServer::ShareResult>> fulfiller;
    };

    struct TrackedShare {
        uint8_t upstream_share_id{0};
        kj::Promise<StratumServer::ShareResult> promise;
    };

    /**
     * Allocates a free upstream shareId and registers the pending downstream
     * promise. The shareId space is 8-bit, so at most 256 shares can be in
     * flight to one upstream; returns nullopt when that window is full.
     */
    std::optional<TrackedShare> trackShare(
        size_t upstream_idx,
        uint8_t downstream_share_id,
        uint32_t session_id,
        uint32_t upstream_job_id = 0) {
        auto paf = kj::newPromiseAndFulfiller<StratumServer::ShareResult>();
        uint8_t u_share_id = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            bool allocated = false;
            for (size_t attempt = 0; attempt < 256; ++attempt) {
                uint8_t candidate = m_next_share_id++;
                uint16_t candidate_key = makeKey(upstream_idx, candidate);
                if (m_pending_shares.find(candidate_key) == m_pending_shares.end()) {
                    u_share_id = candidate;
                    m_pending_shares[candidate_key] = PendingShareReq{
                        downstream_share_id,
                        session_id,
                        upstream_job_id,
                        kj::mv(paf.fulfiller)
                    };
                    allocated = true;
                    break;
                }
            }
            if (!allocated) {
                return std::nullopt;
            }
        }
        return TrackedShare{u_share_id, kj::mv(paf.promise)};
    }

    void handleWriteFailure(size_t upstream_idx, uint8_t upstream_share_id, const std::string& reason = "upstream-write-failed") {
        std::lock_guard<std::mutex> lock(m_mutex);
        uint16_t key = makeKey(upstream_idx, upstream_share_id);
        auto it = m_pending_shares.find(key);
        if (it != m_pending_shares.end()) {
            if (it->second.fulfiller.get() != nullptr) {
                StratumServer::ShareResult res;
                res.status = stratum::capnp::ShareStatus::REJECTED;
                res.reason = reason;
                it->second.fulfiller->fulfill(std::move(res));
            }
            m_pending_shares.erase(it);
        }
    }

    bool handleShareResponse(size_t upstream_idx, const stratum::capnp::ShareResponse::Reader& sr) {
        uint8_t share_id = sr.getShareId();
        uint32_t resp_job_id = sr.getJobId();
        uint16_t key = makeKey(upstream_idx, share_id);

        PendingShareReq req;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_pending_shares.find(key);
            if (it != m_pending_shares.end()) {
                if (it->second.upstream_job_id != 0 &&
                    resp_job_id != 0 &&
                    resp_job_id != it->second.upstream_job_id) {
                    return false;
                }
                req = std::move(it->second);
                m_pending_shares.erase(it);
                found = true;
            }
        }

        if (found && req.fulfiller.get() != nullptr) {
            StratumServer::ShareResult res;
            res.status = sr.getStatus();
            res.block_found = sr.getBlockFound();
            if (sr.hasReason()) {
                auto reason_reader = sr.getReason();
                size_t len = std::min<size_t>(reason_reader.size(), MAX_REJECT_REASON_LEN);
                res.reason.assign(reason_reader.cStr(), len);
            }
            req.fulfiller->fulfill(std::move(res));
            return true;
        }
        return false;
    }

    void cancelUpstreamShares(size_t upstream_idx, const std::string& reason = "upstream-disconnected") {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto it = m_pending_shares.begin(); it != m_pending_shares.end();) {
            if ((it->first >> 8) == static_cast<uint16_t>(upstream_idx)) {
                if (it->second.fulfiller.get() != nullptr) {
                    StratumServer::ShareResult res;
                    res.status = stratum::capnp::ShareStatus::REJECTED;
                    res.reason = reason;
                    it->second.fulfiller->fulfill(std::move(res));
                }
                it = m_pending_shares.erase(it);
            } else {
                ++it;
            }
        }
    }

    void clear(const std::string& reason = "x-server-stopping") {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& [key, req] : m_pending_shares) {
            (void)key;
            if (req.fulfiller.get() != nullptr) {
                StratumServer::ShareResult res;
                res.status = stratum::capnp::ShareStatus::REJECTED;
                res.reason = reason;
                req.fulfiller->fulfill(std::move(res));
            }
        }
        m_pending_shares.clear();
    }

    size_t pendingCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_pending_shares.size();
    }

private:
    static uint16_t makeKey(size_t upstream_idx, uint8_t share_id) {
        return static_cast<uint16_t>((static_cast<uint16_t>(upstream_idx) << 8) | share_id);
    }

    mutable std::mutex m_mutex;
    uint8_t m_next_share_id{1};
    std::unordered_map<uint16_t, PendingShareReq> m_pending_shares;
};

} // namespace stratum_local

