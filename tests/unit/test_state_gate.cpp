#include "stratum-local/config.h"
#include "stratum-local/pool/stratum_pool.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>

using namespace stratum_local;

namespace {

const char* kPath = "/tmp/stratum_pool_test_gate.json";

void write_file(const std::string& contents) {
    std::ofstream out(kPath, std::ios::trunc);
    out << contents;
}

PoolConfig config_for(AccountingMode mode, bool reset) {
    PoolConfig cfg;
    cfg.state_file_path = kPath;
    cfg.pplns.mode = mode;
    cfg.pplns.window_multiplier = 720.0;
    cfg.pplns.window_total_difficulty = 10000.0;
    cfg.reset_state = reset;
    return cfg;
}

} // namespace

int main() {
    // No file: nothing to gate.
    std::remove(kPath);
    assert(gate_state_file(config_for(AccountingMode::WORK_DECAY_EMA, false)));

    // Same mode: loads.
    write_file("{\n  \"version\": 2,\n  \"mode\": \"ema\",\n  \"window_multiplier\": 720,\n"
               "  \"window_total_difficulty\": 10000\n}\n");
    assert(gate_state_file(config_for(AccountingMode::WORK_DECAY_EMA, false)));

    // Window drift keeps the state, which is not observable here beyond returning true.
    write_file("{\n  \"version\": 2,\n  \"mode\": \"ema\",\n  \"window_multiplier\": 360,\n"
               "  \"window_total_difficulty\": 5000\n}\n");
    assert(gate_state_file(config_for(AccountingMode::WORK_DECAY_EMA, false)));

    // Mode mismatch refuses, and the file stays put.
    write_file("{\n  \"version\": 2,\n  \"mode\": \"fifo\",\n}\n");
    assert(!gate_state_file(config_for(AccountingMode::WORK_DECAY_EMA, false)));
    {
        std::ifstream in(kPath);
        assert(in.is_open());
    }

    // Reset moves a mismatched file aside and proceeds.
    assert(gate_state_file(config_for(AccountingMode::WORK_DECAY_EMA, true)));
    {
        std::ifstream in(kPath);
        assert(!in.is_open());
    }

    // Corrupt files are gated the same way.
    write_file("{\n  \"version\": 2,\n}\n");
    assert(!gate_state_file(config_for(AccountingMode::WORK_DECAY_EMA, false)));
    assert(gate_state_file(config_for(AccountingMode::WORK_DECAY_EMA, true)));

    // Invalid JSON is refused.
    write_file("garbage\n");
    assert(!gate_state_file(config_for(AccountingMode::WORK_DECAY_EMA, false)));

    std::cout << "[PASS] state gate refuses mismatched and corrupt files, resets on demand"
              << std::endl;
    return 0;
}
