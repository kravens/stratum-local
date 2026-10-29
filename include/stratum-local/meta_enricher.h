#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <kj/string.h>

#include "stratum.capnp.h"

namespace stratum_local {

struct DecodedOutputInfo {
    std::string type;
    uint64_t value_sats{0};
    std::string value_btc;
    std::string address;
    std::string commitment;
};

/**
 * @brief Downstream JSON Metadata Enricher.
 * Inspects canonical Stratum messages and generates the non-normative _meta
 * object specified in BIP Stratum Local (Appendix C) and server-implementation.md.
 */
class MetaEnricher {
public:
    explicit MetaEnricher(bool is_testnet = false, std::string bech32_hrp = "bc");
    ~MetaEnricher() = default;

    void setNetworkParams(bool is_testnet, std::string bech32_hrp) {
        m_is_testnet = is_testnet;
        m_bech32_hrp = std::move(bech32_hrp);
    }

    std::string toRpcDisplayHash(kj::ArrayPtr<const kj::byte> prevHashWire) const;
    std::string formatNetworkDifficulty(uint32_t nbits) const;
    double calculateDifficultyFromNbits(uint32_t nbits) const;
    std::string formatIsoTimestamp(uint32_t unixTime) const;
    std::string formatBtcAmount(uint64_t sats) const;
    std::string extractPoolGraffiti(kj::ArrayPtr<const kj::byte> scriptSigHead) const;
    std::string printableGraffiti(kj::ArrayPtr<const kj::byte> bytes) const;
    DecodedOutputInfo parseTxOut(const uint8_t* data, size_t len) const;

    /**
     * @brief Injects the _meta object into a canonical MiningJob JSON string.
     */
    std::string enrichMiningJobJson(const stratum::capnp::MiningJob::Reader& job,
                                   const std::string& baseJson) const;

    /**
     * @brief Injects the _meta object into a canonical SetTarget JSON string.
     */
    std::string enrichSetTargetJson(const stratum::capnp::SetTarget::Reader& target,
                                   const std::string& baseJson) const;

    /**
     * @brief Injects the _meta object into a canonical ShareResponse JSON string.
     */
    std::string enrichShareResponseJson(const stratum::capnp::ShareResponse::Reader& resp,
                                       const std::string& baseJson,
                                       const std::string& shareHashHex = "") const;

    /**
     * @brief Injects the _meta object into a canonical RegisterResponse JSON string.
     */
    std::string enrichRegisterResponseJson(const stratum::capnp::RegisterResponse::Reader& resp,
                                          const std::string& baseJson) const;

    /**
     * @brief Enriches any top-level StratumMessage JSON string if applicable.
     */
    std::string enrichMessage(const stratum::capnp::StratumMessage::Reader& msg,
                              const std::string& baseJson,
                              const std::string& shareHashHex = "") const;

private:
    bool m_is_testnet;
    std::string m_bech32_hrp;
};

} // namespace stratum_local
