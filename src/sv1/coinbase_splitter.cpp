#include "stratum-local/sv1/coinbase_splitter.h"
#include <cstring>

namespace stratum_local {

bool CoinbaseSplitter::split_job_to_coinb(
    const MiningJobData& job,
    uint8_t extranonce1_len,
    uint8_t extranonce2_len,
    Sv1CoinbaseSplit& out_split,
    std::span<const uint8_t> miner_vouts,
    uint16_t miner_vout_count,
    std::span<const uint8_t> miner_graffiti) {

    out_split.extranonce1_len = extranonce1_len;
    out_split.extranonce2_len = extranonce2_len;
    out_split.coinb1.clear();
    out_split.coinb2.clear();

    // 1. coinb1:
    // Version (4 bytes LE)
    out_split.coinb1.push_back(static_cast<uint8_t>(job.coinbase_version & 0xff));
    out_split.coinb1.push_back(static_cast<uint8_t>((job.coinbase_version >> 8) & 0xff));
    out_split.coinb1.push_back(static_cast<uint8_t>((job.coinbase_version >> 16) & 0xff));
    out_split.coinb1.push_back(static_cast<uint8_t>((job.coinbase_version >> 24) & 0xff));

    // Vin count = 1
    write_compact_size(1, out_split.coinb1);

    // Prevout hash (32 zero bytes)
    out_split.coinb1.insert(out_split.coinb1.end(), 32, 0x00);
    // Prevout index (0xFFFFFFFF)
    out_split.coinb1.insert(out_split.coinb1.end(), 4, 0xff);

    // scriptSig length: len(script_sig_head) + extranonce1_len + extranonce2_len + len(template_graffiti) + len(miner_graffiti) + len(script_sig_tail)
    size_t total_script_len = job.script_sig_head.size() + extranonce1_len + extranonce2_len + job.template_graffiti.size() + miner_graffiti.size() + job.script_sig_tail.size();
    write_compact_size(total_script_len, out_split.coinb1);

    // script_sig_head
    out_split.coinb1.insert(out_split.coinb1.end(), job.script_sig_head.begin(), job.script_sig_head.end());

    // 2. coinb2:
    // template_graffiti + miner_graffiti + script_sig_tail (if any)
    if (!job.template_graffiti.empty()) {
        out_split.coinb2.insert(out_split.coinb2.end(), job.template_graffiti.begin(), job.template_graffiti.end());
    }
    if (!miner_graffiti.empty()) {
        out_split.coinb2.insert(out_split.coinb2.end(), miner_graffiti.begin(), miner_graffiti.end());
    }
    if (!job.script_sig_tail.empty()) {
        out_split.coinb2.insert(out_split.coinb2.end(), job.script_sig_tail.begin(), job.script_sig_tail.end());
    }

    // Sequence (4 bytes LE)
    out_split.coinb2.push_back(static_cast<uint8_t>(job.coinbase_sequence & 0xff));
    out_split.coinb2.push_back(static_cast<uint8_t>((job.coinbase_sequence >> 8) & 0xff));
    out_split.coinb2.push_back(static_cast<uint8_t>((job.coinbase_sequence >> 16) & 0xff));
    out_split.coinb2.push_back(static_cast<uint8_t>((job.coinbase_sequence >> 24) & 0xff));

    // Fold miner outputs paying an already-present script into that template
    // output so the coinbase never carries the same script twice.
    MergedCoinbaseVouts merged;
    merge_duplicate_vouts(miner_vouts, miner_vout_count,
                          job.template_vouts, job.template_vout_count, merged);

    // Vout count: surviving miner vouts + template vouts
    uint64_t total_vouts = static_cast<uint64_t>(merged.miner_vout_count) + merged.template_vout_count;
    write_compact_size(total_vouts, out_split.coinb2);

    // miner_vouts (if any)
    if (!merged.miner_vouts.empty() && merged.miner_vout_count > 0) {
        out_split.coinb2.insert(out_split.coinb2.end(), merged.miner_vouts.begin(), merged.miner_vouts.end());
    }

    // template_vouts
    if (!merged.template_vouts.empty()) {
        out_split.coinb2.insert(out_split.coinb2.end(), merged.template_vouts.begin(), merged.template_vouts.end());
    }

    // Locktime (4 bytes LE)
    out_split.coinb2.push_back(static_cast<uint8_t>(job.coinbase_lock_time & 0xff));
    out_split.coinb2.push_back(static_cast<uint8_t>((job.coinbase_lock_time >> 8) & 0xff));
    out_split.coinb2.push_back(static_cast<uint8_t>((job.coinbase_lock_time >> 16) & 0xff));
    out_split.coinb2.push_back(static_cast<uint8_t>((job.coinbase_lock_time >> 24) & 0xff));

    return true;
}

bool CoinbaseSplitter::parse_coinb_to_job(
    std::span<const uint8_t> coinb1,
    std::span<const uint8_t> coinb2,
    std::span<const uint8_t> extranonce1,
    uint8_t extranonce2_size,
    MiningJobData& out_job) {

    if (coinb1.size() < 42 || coinb2.size() < 9) {
        return false;
    }

    size_t c1_ofs = 0;
    // 1. Version (4 bytes LE)
    out_job.coinbase_version = static_cast<uint32_t>(coinb1[c1_ofs]) |
                               (static_cast<uint32_t>(coinb1[c1_ofs + 1]) << 8) |
                               (static_cast<uint32_t>(coinb1[c1_ofs + 2]) << 16) |
                               (static_cast<uint32_t>(coinb1[c1_ofs + 3]) << 24);
    c1_ofs += 4;

    // 2. Vin count CompactSize (must be 1 for coinbase)
    uint64_t vin_count = 0;
    size_t consumed = 0;
    if (!read_compact_size(coinb1.subspan(c1_ofs), vin_count, consumed) || vin_count != 1) {
        return false;
    }
    c1_ofs += consumed;

    // 3. Prevout (36 bytes: 32 bytes 0x00 + 4 bytes 0xff)
    if (c1_ofs + 36 > coinb1.size()) return false;
    c1_ofs += 36;

    // 4. scriptSig length CompactSize
    uint64_t script_sig_len = 0;
    if (!read_compact_size(coinb1.subspan(c1_ofs), script_sig_len, consumed)) {
        return false;
    }
    c1_ofs += consumed;

    // The remaining bytes of coinb1 are the leading scriptSig bytes (e.g. BIP34 height)
    std::span<const uint8_t> coinb1_script_prefix = coinb1.subspan(c1_ofs);
    out_job.script_sig_head.assign(coinb1_script_prefix.begin(), coinb1_script_prefix.end());
    out_job.script_sig_head.insert(out_job.script_sig_head.end(), extranonce1.begin(), extranonce1.end());

    // Calculate trailing scriptSig bytes in coinb2
    size_t head_consumed = coinb1_script_prefix.size() + extranonce1.size() + extranonce2_size;
    size_t tail_len = (script_sig_len > head_consumed) ? (script_sig_len - head_consumed) : 0;

    size_t c2_ofs = 0;
    if (tail_len > 0) {
        if (c2_ofs + tail_len > coinb2.size()) return false;
        out_job.script_sig_tail.assign(coinb2.begin() + static_cast<std::ptrdiff_t>(c2_ofs),
                                     coinb2.begin() + static_cast<std::ptrdiff_t>(c2_ofs + tail_len));
        c2_ofs += tail_len;
    } else {
        out_job.script_sig_tail.clear();
    }

    // 5. Sequence (4 bytes LE)
    if (c2_ofs + 4 > coinb2.size()) return false;
    out_job.coinbase_sequence = static_cast<uint32_t>(coinb2[c2_ofs]) |
                                (static_cast<uint32_t>(coinb2[c2_ofs + 1]) << 8) |
                                (static_cast<uint32_t>(coinb2[c2_ofs + 2]) << 16) |
                                (static_cast<uint32_t>(coinb2[c2_ofs + 3]) << 24);
    c2_ofs += 4;

    // 6. Vout count CompactSize
    uint64_t vout_count = 0;
    if (!read_compact_size(coinb2.subspan(c2_ofs), vout_count, consumed)) {
        return false;
    }
    c2_ofs += consumed;
    out_job.template_vout_count = static_cast<uint16_t>(vout_count);

    // Outputs: all bytes before the final 4-byte locktime
    if (c2_ofs + 4 > coinb2.size()) return false;
    size_t outputs_len = coinb2.size() - c2_ofs - 4;
    out_job.template_vouts.assign(coinb2.begin() + static_cast<std::ptrdiff_t>(c2_ofs),
                                 coinb2.begin() + static_cast<std::ptrdiff_t>(c2_ofs + outputs_len));
    c2_ofs += outputs_len;

    // Sum output values so downstream miners can verify unallocatedSats + templateVouts.
    {
        std::span<const uint8_t> outputs(out_job.template_vouts);
        size_t o_ofs = 0;
        uint64_t total_sats = 0;
        for (uint64_t i = 0; i < vout_count; ++i) {
            if (o_ofs + 8 > outputs.size()) return false;
            uint64_t value = 0;
            for (int b = 0; b < 8; ++b) {
                value |= static_cast<uint64_t>(outputs[o_ofs + static_cast<size_t>(b)]) << (8 * b);
            }
            o_ofs += 8;
            uint64_t spk_len = 0;
            if (!read_compact_size(outputs.subspan(o_ofs), spk_len, consumed)) return false;
            o_ofs += consumed;
            if (o_ofs + spk_len > outputs.size()) return false;
            o_ofs += spk_len;
            total_sats += value;
        }
        if (o_ofs != outputs.size()) return false;
        out_job.total_sats = total_sats;
    }

    // 7. Locktime (4 bytes LE)
    out_job.coinbase_lock_time = static_cast<uint32_t>(coinb2[c2_ofs]) |
                                 (static_cast<uint32_t>(coinb2[c2_ofs + 1]) << 8) |
                                 (static_cast<uint32_t>(coinb2[c2_ofs + 2]) << 16) |
                                 (static_cast<uint32_t>(coinb2[c2_ofs + 3]) << 24);

    out_job.unallocated_sats = 0;
    out_job.graffiti_budget = 0;
    out_job.script_sig_len = static_cast<uint8_t>(script_sig_len);
    out_job.coinbase_weight_budget = 0;

    return true;
}

std::vector<uint8_t> CoinbaseSplitter::assemble_coinbase_from_coinb(
    std::span<const uint8_t> coinb1,
    std::span<const uint8_t> extranonce1,
    std::span<const uint8_t> extranonce2,
    std::span<const uint8_t> coinb2) {

    std::vector<uint8_t> cb;
    cb.reserve(coinb1.size() + extranonce1.size() + extranonce2.size() + coinb2.size());
    cb.insert(cb.end(), coinb1.begin(), coinb1.end());
    cb.insert(cb.end(), extranonce1.begin(), extranonce1.end());
    cb.insert(cb.end(), extranonce2.begin(), extranonce2.end());
    cb.insert(cb.end(), coinb2.begin(), coinb2.end());
    return cb;
}

std::array<uint8_t, 32> CoinbaseSplitter::compute_cb_txid(
    std::span<const uint8_t> coinb1,
    std::span<const uint8_t> extranonce1,
    std::span<const uint8_t> extranonce2,
    std::span<const uint8_t> coinb2) {

    auto cb = assemble_coinbase_from_coinb(coinb1, extranonce1, extranonce2, coinb2);
    return sha256d(cb);
}

} // namespace stratum_local
