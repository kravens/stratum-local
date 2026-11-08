#pragma once

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace stratum_local {

// A serialized MiningJob is immutable once built. Producers, caches and
// broadcast queues share the same allocation.
using JobBuffer = std::shared_ptr<const std::vector<uint8_t>>;

inline JobBuffer makeJobBuffer(std::vector<uint8_t> bytes) {
    return std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
}

} // namespace stratum_local
