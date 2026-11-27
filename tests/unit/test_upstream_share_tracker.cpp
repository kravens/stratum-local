#include "stratum-local/upstream_share_tracker.h"

#include <capnp/message.h>
#include <cassert>
#include <iostream>
#include <set>

using stratum_local::UpstreamShareTracker;

namespace {

void respond(UpstreamShareTracker& tracker, size_t upstream_idx, uint8_t share_id) {
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto sr = root.initShareResponse();
    sr.setShareId(share_id);
    sr.setJobId(1);
    sr.setStatus(stratum::capnp::ShareStatus::ACCEPTED);
    sr.setBlockFound(false);
    bool handled = tracker.handleShareResponse(upstream_idx, sr);
    assert(handled);
}

} // namespace

// The shareId key space is 8-bit per upstream: exactly 256 can be in flight,
// the 257th must be refused instead of silently replacing a pending share.
void test_tracker_caps_the_in_flight_window() {
    std::cout << "[RUN] test_tracker_caps_the_in_flight_window..." << std::endl;

    UpstreamShareTracker tracker;
    std::set<uint8_t> ids;
    for (size_t i = 0; i < 256; ++i) {
        auto tracked = tracker.trackShare(0, static_cast<uint8_t>(i), 7);
        assert(tracked.has_value());
        assert(ids.insert(tracked->upstream_share_id).second);
    }
    assert(tracker.pendingCount() == 256);
    assert(!tracker.trackShare(0, 0, 7).has_value());

    // A response frees exactly one slot; the next allocation must not clobber
    // one of the 255 still-pending shares.
    respond(tracker, 0, *ids.begin());
    ids.erase(ids.begin());
    assert(tracker.pendingCount() == 255);

    auto reused = tracker.trackShare(0, 0, 7);
    assert(reused.has_value());
    assert(ids.count(reused->upstream_share_id) == 0);
    ids.insert(reused->upstream_share_id);
    assert(tracker.pendingCount() == 256);
    assert(!tracker.trackShare(0, 0, 7).has_value());

    std::cout << "  [PASS] 256 in-flight shares capped, freed slot reused without clobbering" << std::endl;
}

// Independent upstream connections have independent 8-bit shareId spaces.
void test_tracker_windows_are_per_upstream() {
    std::cout << "[RUN] test_tracker_windows_are_per_upstream..." << std::endl;

    UpstreamShareTracker tracker;
    for (size_t i = 0; i < 256; ++i) {
        assert(tracker.trackShare(0, static_cast<uint8_t>(i), 1).has_value());
    }
    assert(!tracker.trackShare(0, 0, 1).has_value());

    for (size_t i = 0; i < 256; ++i) {
        assert(tracker.trackShare(1, static_cast<uint8_t>(i), 2).has_value());
    }
    assert(tracker.pendingCount() == 512);

    std::cout << "  [PASS] upstream index 1 keeps its own full window" << std::endl;
}

// Wrapping m_next_share_id past 255 must keep allocating free identifiers.
void test_tracker_allocation_wraps_safely() {
    std::cout << "[RUN] test_tracker_allocation_wraps_safely..." << std::endl;

    UpstreamShareTracker tracker;
    std::set<uint8_t> ids;
    for (size_t round = 0; round < 4; ++round) {
        for (size_t i = 0; i < 256; ++i) {
            auto tracked = tracker.trackShare(0, static_cast<uint8_t>(i), 3);
            assert(tracked.has_value());
            assert(ids.count(tracked->upstream_share_id) == 0);
            ids.insert(tracked->upstream_share_id);
        }
        assert(!tracker.trackShare(0, 0, 3).has_value());
        for (uint8_t id : ids) {
            respond(tracker, 0, id);
        }
        ids.clear();
        assert(tracker.pendingCount() == 0);
    }

    std::cout << "  [PASS] shareId allocation stays collision-free across wraps" << std::endl;
}

void test_tracker_job_id_correlation_and_reason_truncation() {
    std::cout << "[RUN] test_tracker_job_id_correlation_and_reason_truncation..." << std::endl;

    auto io = kj::setupAsyncIo();
    UpstreamShareTracker tracker;
    auto tracked = tracker.trackShare(0, 7, 11, /*upstream_job_id=*/42);
    assert(tracked.has_value());
    uint8_t uid = tracked->upstream_share_id;

    // 1. Mismatched jobId must NOT consume the pending share
    {
        ::capnp::MallocMessageBuilder msg;
        auto sr = msg.initRoot<stratum::capnp::StratumMessage>().initShareResponse();
        sr.setShareId(uid);
        sr.setJobId(99);
        sr.setStatus(stratum::capnp::ShareStatus::REJECTED);
        sr.setReason("wrong-job");
        assert(!tracker.handleShareResponse(0, sr));
        assert(tracker.pendingCount() == 1);
    }

    // 2. Matching jobId fulfills promise and truncates reason to MAX_REJECT_REASON_LEN (128B)
    {
        ::capnp::MallocMessageBuilder msg;
        auto sr = msg.initRoot<stratum::capnp::StratumMessage>().initShareResponse();
        sr.setShareId(uid);
        sr.setJobId(42);
        sr.setStatus(stratum::capnp::ShareStatus::REJECTED);
        std::string long_reason(200, 'x');
        sr.setReason(long_reason);
        assert(tracker.handleShareResponse(0, sr));
        assert(tracker.pendingCount() == 0);

        auto res = tracked->promise.wait(io.waitScope);
        assert(res.status == stratum::capnp::ShareStatus::REJECTED);
        assert(res.reason.size() == stratum_local::MAX_REJECT_REASON_LEN);
    }

    std::cout << "  [PASS] jobId mismatch ignored and oversized reason truncated to 128 bytes" << std::endl;
}

int main() {
    test_tracker_caps_the_in_flight_window();
    test_tracker_windows_are_per_upstream();
    test_tracker_allocation_wraps_safely();
    test_tracker_job_id_correlation_and_reason_truncation();
    std::cout << "\n>>> ALL UPSTREAM SHARE TRACKER TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
