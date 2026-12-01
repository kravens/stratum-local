#include "stratum-local/meta_enricher.h"
#include "stratum-local/json_codec.h"
#include "stratum-local/common.h"
#include "stratum-local/vardiff.h"
#include "stratum-local/compat/segwit_addr.h"
#include "stratum-local/compat/libbase58.h"

#include <ctime>
#include <iomanip>
#include <sstream>
#include <cstring>
#include <cmath>

namespace stratum_local {

namespace {

std::string escape_json_string(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

} // anonymous namespace

MetaEnricher::MetaEnricher(bool is_testnet, std::string bech32_hrp)
    : m_is_testnet(is_testnet), m_bech32_hrp(std::move(bech32_hrp)) {}

std::string MetaEnricher::toRpcDisplayHash(kj::ArrayPtr<const kj::byte> prevHashWire) const {
    if (prevHashWire.size() != 32) return "";
    static const char hex_digits[] = "0123456789abcdef";
    std::string reversed_hex;
    reversed_hex.reserve(64);

    for (int i = 31; i >= 0; --i) {
        uint8_t b = static_cast<uint8_t>(prevHashWire[static_cast<size_t>(i)]);
        reversed_hex.push_back(hex_digits[(b >> 4) & 0x0F]);
        reversed_hex.push_back(hex_digits[b & 0x0F]);
    }
    return reversed_hex;
}

double MetaEnricher::calculateDifficultyFromNbits(uint32_t nbits) const {
    auto target = target_from_nbits(nbits);
    return difficulty_from_target(target);
}

std::string MetaEnricher::formatNetworkDifficulty(uint32_t nbits) const {
    double diff = calculateDifficultyFromNbits(nbits);
    if (std::isnan(diff) || std::isinf(diff) || diff <= 0.0) {
        return "0.00";
    }
    char buf[64];
    if (diff >= 1e15) {
        snprintf(buf, sizeof(buf), "%.2f P", diff / 1e15);
    } else if (diff >= 1e12) {
        snprintf(buf, sizeof(buf), "%.2f T", diff / 1e12);
    } else if (diff >= 1e9) {
        snprintf(buf, sizeof(buf), "%.2f G", diff / 1e9);
    } else if (diff >= 1e6) {
        snprintf(buf, sizeof(buf), "%.2f M", diff / 1e6);
    } else if (diff >= 1e3) {
        snprintf(buf, sizeof(buf), "%.2f K", diff / 1e3);
    } else {
        snprintf(buf, sizeof(buf), "%.2f", diff);
    }
    return std::string(buf);
}

std::string MetaEnricher::formatIsoTimestamp(uint32_t unixTime) const {
    std::time_t t = static_cast<std::time_t>(unixTime);
    std::tm tm_buf{};
    gmtime_r(&t, &tm_buf);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_buf);
    return std::string(buf);
}

std::string MetaEnricher::formatBtcAmount(uint64_t sats) const {
    char buf[32];
    uint64_t whole = sats / 100000000ULL;
    uint64_t frac = sats % 100000000ULL;
    snprintf(buf, sizeof(buf), "%llu.%08llu", static_cast<unsigned long long>(whole),
             static_cast<unsigned long long>(frac));
    return std::string(buf);
}

std::string MetaEnricher::extractPoolGraffiti(kj::ArrayPtr<const kj::byte> scriptSigHead) const {
    if (scriptSigHead.size() == 0) return "";
    uint8_t push_len = static_cast<uint8_t>(scriptSigHead[0]);
    if (push_len >= 1 && push_len <= 8 && scriptSigHead.size() > 1 + static_cast<size_t>(push_len)) {
        size_t banner_offset = 1 + static_cast<size_t>(push_len);
        std::string banner;
        for (size_t i = banner_offset; i < scriptSigHead.size(); ++i) {
            char c = static_cast<char>(scriptSigHead[i]);
            if (c >= 32 && c <= 126) {
                banner.push_back(c);
            } else {
                return "";
            }
        }
        return banner;
    }
    return "";
}

std::string MetaEnricher::printableGraffiti(kj::ArrayPtr<const kj::byte> bytes) const {
    std::string out;
    out.reserve(bytes.size());
    for (auto b : bytes) {
        char c = static_cast<char>(b);
        if (c < 32 || c > 126) return "";
        out.push_back(c);
    }
    return out;
}

DecodedOutputInfo MetaEnricher::parseTxOut(const uint8_t* data, size_t len) const {
    DecodedOutputInfo out;
    if (len < 9) {
        out.type = "unknown";
        return out;
    }

    uint64_t sats = 0;
    memcpy(&sats, data, 8);
    out.value_sats = sats;
    out.value_btc = formatBtcAmount(sats);

    uint64_t script_len = 0;
    size_t consumed = 0;
    if (!read_compact_size(std::span<const uint8_t>(data + 8, len - 8), script_len, consumed)) {
        out.type = "unknown";
        return out;
    }

    size_t script_offset = 8 + consumed;
    if (len < script_offset + script_len) {
        out.type = "unknown";
        return out;
    }
    const uint8_t* script = data + script_offset;

    // 1. SegWit Witness Commitment: OP_RETURN 0x24 0xaa 0x21 0xa9 0xed <32B>
    static const uint8_t witness_magic[4] = {0xaa, 0x21, 0xa9, 0xed};
    if (script_len == 38 && script[0] == 0x6a && script[1] == 0x24 &&
        memcmp(script + 2, witness_magic, 4) == 0) {
        out.type = "witnessCommitment";
        out.commitment = to_hex_string(kj::arrayPtr(script + 6, 32));
        return out;
    }

    // 2. P2WPKH: OP_0 (0x00) OP_PUSHDATA_20 (0x14) <20B>
    if (script_len == 22 && script[0] == 0x00 && script[1] == 0x14) {
        out.type = "p2wpkh";
        char addr[128] = {0};
        if (segwit_addr_encode(addr, m_bech32_hrp.c_str(), 0, script + 2, 20)) {
            out.address = addr;
        }
        return out;
    }

    // 3. P2WSH: OP_0 (0x00) OP_PUSHDATA_32 (0x20) <32B>
    if (script_len == 34 && script[0] == 0x00 && script[1] == 0x20) {
        out.type = "p2wsh";
        char addr[128] = {0};
        if (segwit_addr_encode(addr, m_bech32_hrp.c_str(), 0, script + 2, 32)) {
            out.address = addr;
        }
        return out;
    }

    // 4. P2TR: OP_1 (0x51) OP_PUSHDATA_32 (0x20) <32B>
    if (script_len == 34 && script[0] == 0x51 && script[1] == 0x20) {
        out.type = "p2tr";
        char addr[128] = {0};
        if (segwit_addr_encode(addr, m_bech32_hrp.c_str(), 1, script + 2, 32)) {
            out.address = addr;
        }
        return out;
    }

    // 5. P2PKH: OP_DUP OP_HASH160 0x14 <20B> OP_EQUALVERIFY OP_CHECKSIG
    if (script_len == 25 && script[0] == 0x76 && script[1] == 0xa9 && script[2] == 0x14 &&
        script[23] == 0x88 && script[24] == 0xac) {
        out.type = "p2pkh";
        char addr[128] = {0};
        size_t sz = sizeof(addr);
        uint8_t ver = m_is_testnet ? 0x6f : 0x00;
        if (b58check_enc(addr, &sz, ver, script + 3, 20)) {
            out.address = addr;
        }
        return out;
    }

    // 6. P2SH: OP_HASH160 0x14 <20B> OP_EQUAL
    if (script_len == 23 && script[0] == 0xa9 && script[1] == 0x14 && script[22] == 0x87) {
        out.type = "p2sh";
        char addr[128] = {0};
        size_t sz = sizeof(addr);
        uint8_t ver = m_is_testnet ? 0xc4 : 0x05;
        if (b58check_enc(addr, &sz, ver, script + 2, 20)) {
            out.address = addr;
        }
        return out;
    }

    // 7. Generic OP_RETURN
    if (script_len > 0 && script[0] == 0x6a) {
        out.type = "op_return";
        if (script_len > 1) {
            const uint8_t* raw = script + 1;
            size_t raw_len = static_cast<size_t>(script_len - 1);
            const uint8_t* payload = raw;
            size_t payload_len = raw_len;

            // Unwrap a single canonical pushdata opcode if it spans the full remainder.
            if (payload_len >= 2) {
                uint8_t op = payload[0];
                if (op >= 0x01 && op <= 0x4b && payload_len == 1 + static_cast<size_t>(op)) {
                    payload += 1;
                    payload_len = op;
                } else if (op == 0x4c && payload_len >= 2 &&
                           payload_len == 2 + static_cast<size_t>(payload[1])) {
                    payload_len = payload[1];
                    payload += 2;
                } else if (op == 0x4d && payload_len >= 3) {
                    size_t n = static_cast<size_t>(payload[1]) | (static_cast<size_t>(payload[2]) << 8);
                    if (payload_len == 3 + n) {
                        payload += 3;
                        payload_len = n;
                    }
                } else if (op == 0x4e && payload_len >= 5) {
                    size_t n = static_cast<size_t>(payload[1]) |
                               (static_cast<size_t>(payload[2]) << 8) |
                               (static_cast<size_t>(payload[3]) << 16) |
                               (static_cast<size_t>(payload[4]) << 24);
                    if (payload_len == 5 + n) {
                        payload += 5;
                        payload_len = n;
                    }
                }
            }
            std::string ascii = printableGraffiti(kj::arrayPtr(payload, payload_len));
            out.commitment = !ascii.empty() ? std::move(ascii) : to_hex_string(kj::arrayPtr(raw, raw_len));
        }
        return out;
    }

    out.type = "unknown";
    return out;
}

std::string MetaEnricher::enrichMiningJobJson(const stratum::capnp::MiningJob::Reader& job,
                                            const std::string& baseJson) const {
    if (baseJson.size() < 2 || baseJson.substr(baseJson.size() - 2) != "}}") {
        return baseJson;
    }

    std::ostringstream meta;
    meta << ",\"_meta\":{";

    // blockHash
    meta << "\"blockHash\":\"" << toRpcDisplayHash(job.getPrevHash()) << "\"";

    // networkDifficulty
    meta << ",\"networkDifficulty\":\"" << formatNetworkDifficulty(job.getNbits()) << "\"";

    // versionHex
    char v_hex[32];
    snprintf(v_hex, sizeof(v_hex), "0x%08x", job.getVersion());
    meta << ",\"versionHex\":\"" << v_hex << "\"";

    // versionRollingMaskHex
    char m_hex[32];
    snprintf(m_hex, sizeof(m_hex), "0x%08x", job.getVersionRollingMask());
    meta << ",\"versionRollingMaskHex\":\"" << m_hex << "\"";

    // ntimeIso
    std::string ntime_iso = formatIsoTimestamp(job.getNtime());
    meta << ",\"ntimeIso\":\"" << ntime_iso << "\"";

    // totalRewardBtc
    meta << ",\"totalRewardBtc\":\"" << formatBtcAmount(job.getTotalSats()) << "\"";

    // unallocatedRewardBtc
    meta << ",\"unallocatedRewardBtc\":\"" << formatBtcAmount(job.getUnallocatedSats()) << "\"";

    // poolGraffiti (if present)
    std::string graffiti = extractPoolGraffiti(job.getScriptSigHead());
    if (graffiti.empty()) {
        graffiti = printableGraffiti(job.getTemplateGraffiti());
    }
    if (!graffiti.empty()) {
        meta << ",\"poolGraffiti\":\"" << escape_json_string(graffiti) << "\"";
    }

    // decodedOutputs
    meta << ",\"decodedOutputs\":[";
    auto template_vouts_data = job.getTemplateVouts();
    uint16_t vout_count = job.getTemplateVoutCount();
    const uint8_t* ptr = template_vouts_data.begin();
    size_t remaining = template_vouts_data.size();
    bool first = true;
    for (uint16_t i = 0; i < vout_count && remaining >= 9; ++i) {
        uint64_t script_len = 0;
        size_t consumed = 0;
        if (!read_compact_size(std::span<const uint8_t>(ptr + 8, remaining - 8), script_len, consumed)) {
            break;
        }
        size_t txout_size = 8 + consumed + script_len;
        if (remaining < txout_size) {
            break;
        }
        if (!first) meta << ",";
        first = false;
        auto decoded = parseTxOut(ptr, txout_size);
        meta << "{";
        meta << "\"type\":\"" << decoded.type << "\"";
        meta << ",\"valueSats\":\"" << decoded.value_sats << "\"";
        meta << ",\"valueBtc\":\"" << decoded.value_btc << "\"";
        if (!decoded.address.empty()) {
            meta << ",\"address\":\"" << decoded.address << "\"";
        }
        if (!decoded.commitment.empty()) {
            meta << ",\"commitment\":\"" << escape_json_string(decoded.commitment) << "\"";
        }
        meta << "}";
        ptr += txout_size;
        remaining -= txout_size;
    }
    meta << "]";

    meta << "}}}";

    std::string enriched = baseJson.substr(0, baseJson.size() - 2);
    enriched.append(meta.str());
    return enriched;
}

std::string MetaEnricher::enrichSetTargetJson(const stratum::capnp::SetTarget::Reader& target,
                                            const std::string& baseJson) const {
    if (baseJson.size() < 2 || baseJson.substr(baseJson.size() - 2) != "}}") {
        return baseJson;
    }

    auto target_bytes = target.getTarget();
    std::array<uint8_t, 32> t_arr{};
    if (target_bytes.size() == 32) {
        memcpy(t_arr.data(), target_bytes.begin(), 32);
    }
    double diff = difficulty_from_target(t_arr);

    std::ostringstream meta;
    meta << ",\"_meta\":{\"difficulty\":" << std::defaultfloat << diff << "}}}";

    std::string enriched = baseJson.substr(0, baseJson.size() - 2);
    enriched.append(meta.str());
    return enriched;
}

std::string MetaEnricher::enrichShareResponseJson(const stratum::capnp::ShareResponse::Reader& resp,
                                                const std::string& baseJson,
                                                const std::string& shareHashHex) const {
    if (baseJson.size() < 2 || baseJson.substr(baseJson.size() - 2) != "}}") {
        return baseJson;
    }

    const char* desc = "Unknown";
    switch (resp.getStatus()) {
        case stratum::capnp::ShareStatus::ACCEPTED:
            desc = "Share accepted";
            break;
        case stratum::capnp::ShareStatus::STALE:
            desc = "Stale share";
            break;
        case stratum::capnp::ShareStatus::REJECTED:
            desc = "Share rejected";
            break;
    }

    std::ostringstream meta;
    meta << ",\"_meta\":{\"statusDescription\":\"" << desc << "\"";
    if (!shareHashHex.empty()) {
        meta << ",\"shareHash\":\"" << shareHashHex << "\"";
    }
    meta << "}}}";

    std::string enriched = baseJson.substr(0, baseJson.size() - 2);
    enriched.append(meta.str());
    return enriched;
}

std::string MetaEnricher::enrichRegisterResponseJson(const stratum::capnp::RegisterResponse::Reader& resp,
                                                    const std::string& baseJson) const {
    if (baseJson.size() < 2 || baseJson.substr(baseJson.size() - 2) != "}}") {
        return baseJson;
    }

    std::ostringstream meta;
    meta << ",\"_meta\":{";

    uint32_t magic = resp.getNetworkMagic();
    const char* net_name = "unknown";
    if (magic == 0xD9B4BEF9) net_name = "mainnet";
    else if (magic == 0x283F161C) net_name = "testnet4";
    else if (magic == 0x40CF030A) net_name = "signet";
    else if (magic == 0xDAB5BFFA) net_name = "regtest";

    char magic_hex[16];
    snprintf(magic_hex, sizeof(magic_hex), "0x%08x", magic);

    meta << "\"networkName\":\"" << net_name << "\"";
    meta << ",\"networkMagicHex\":\"" << magic_hex << "\"";
    meta << "}}}";

    std::string enriched = baseJson.substr(0, baseJson.size() - 2);
    enriched.append(meta.str());
    return enriched;
}

std::string MetaEnricher::enrichMessage(const stratum::capnp::StratumMessage::Reader& msg,
                                      const std::string& baseJson,
                                      const std::string& shareHashHex) const {
    if (msg.isMiningJob()) {
        return enrichMiningJobJson(msg.getMiningJob(), baseJson);
    } else if (msg.isSetTarget()) {
        return enrichSetTargetJson(msg.getSetTarget(), baseJson);
    } else if (msg.isShareResponse()) {
        return enrichShareResponseJson(msg.getShareResponse(), baseJson, shareHashHex);
    } else if (msg.isRegisterResponse()) {
        return enrichRegisterResponseJson(msg.getRegisterResponse(), baseJson);
    }
    return baseJson;
}

} // namespace stratum_local
