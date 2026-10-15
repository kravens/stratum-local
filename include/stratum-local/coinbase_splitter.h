#pragma once

#include <cstdint>
#include <span>
#include <vector>
#include <array>
#include "stratum-local/common.h"
#include "stratum-local/mining_client.h"

namespace stratum_local {

struct Sv1CoinbaseSplit {
    std::vector<uint8_t> coinb1;
    std::vector<uint8_t> coinb2;
    uint8_t extranonce1_len{2};
    uint8_t extranonce2_len{2};
};

/**
 * Bidirectional Coinbase Splitter & Assembler.
 * Translates between Stratum Local MiningJobData and Stratum V1 (coinb1, coinb2) representations.
 */
class CoinbaseSplitter {
public:
    /**
     * Splits a Stratum Local MiningJobData into SV1 coinb1 and coinb2 (Mode A).
     *
     * In SV1:
     *   coinbase = coinb1 || extranonce1 || extranonce2 || coinb2
     * In Stratum Local:
     *   coinbase = tx_header || scriptSigHead || workerNonce (4B LE) || graffiti || scriptSigTail || tx_suffix
     *
     * When extranonce1_len + extranonce2_len == 4:
     *   extranonce1 || extranonce2 forms workerNonce (4 bytes LE).
     * When extranonce1_len == 4 && extranonce2_len == 4:
     *   extranonce1 is workerNonce (4 bytes LE) and extranonce2 is graffiti (4 bytes).
     */
    static bool split_job_to_coinb(
        const MiningJobData& job,
        uint8_t extranonce1_len,
        uint8_t extranonce2_len,
        Sv1CoinbaseSplit& out_split);

    /**
     * Parses an SV1 template into a Stratum Local MiningJobData (Mode B).
     *
     * Parses coinb1 to extract version, vin, BIP34 height prefix.
     * Appends upstream extranonce1 to scriptSigHead.
     * Allocates extranonce2 slot to workerNonce.
     * Parses coinb2 to extract scriptSigTail, sequence, templateVouts, and locktime.
     */
    static bool parse_coinb_to_job(
        std::span<const uint8_t> coinb1,
        std::span<const uint8_t> coinb2,
        std::span<const uint8_t> extranonce1,
        uint8_t extranonce2_size,
        MiningJobData& out_job);

    /**
     * Assembles a full raw coinbase transaction by byte concatenation:
     * coinb1 || extranonce1 || extranonce2 || coinb2
     */
    static std::vector<uint8_t> assemble_coinbase_from_coinb(
        std::span<const uint8_t> coinb1,
        std::span<const uint8_t> extranonce1,
        std::span<const uint8_t> extranonce2,
        std::span<const uint8_t> coinb2);

    /**
     * Computes coinbase txid (SHA256d of assembled coinbase transaction).
     */
    static std::array<uint8_t, 32> compute_cb_txid(
        std::span<const uint8_t> coinb1,
        std::span<const uint8_t> extranonce1,
        std::span<const uint8_t> extranonce2,
        std::span<const uint8_t> coinb2);
};

} // namespace stratum_local
