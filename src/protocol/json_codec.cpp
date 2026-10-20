#include "stratum-local/proto/json_codec.h"

#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace stratum_local {

static inline int hex_char_to_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string to_hex_string(kj::ArrayPtr<const kj::byte> bytes) {
    static const char hex_digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (kj::byte b : bytes) {
        out.push_back(hex_digits[(static_cast<uint8_t>(b) >> 4) & 0x0F]);
        out.push_back(hex_digits[static_cast<uint8_t>(b) & 0x0F]);
    }
    return out;
}

std::vector<uint8_t> from_hex_string(kj::ArrayPtr<const char> hex) {
    std::vector<uint8_t> bytes;
    if (hex.size() % 2 != 0) {
        return bytes;
    }
    bytes.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = hex_char_to_val(hex[i]);
        int lo = hex_char_to_val(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            bytes.clear();
            return bytes;
        }
        bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return bytes;
}

void HexDataHandler::encode(const capnp::JsonCodec& /*codec*/, capnp::Data::Reader input,
                            capnp::JsonValue::Builder output) const {
    output.setString(to_hex_string(input));
}

capnp::Orphan<capnp::Data> HexDataHandler::decode(const capnp::JsonCodec& /*codec*/,
                                                 capnp::JsonValue::Reader input,
                                                 capnp::Orphanage orphanage) const {
    if (!input.isString()) {
        return capnp::Orphan<capnp::Data>();
    }
    auto hex_str = input.getString();
    auto bytes = from_hex_string(hex_str.asArray());
    auto orphan = orphanage.newOrphan<capnp::Data>(static_cast<uint32_t>(bytes.size()));
    if (!bytes.empty()) {
        memcpy(orphan.get().begin(), bytes.data(), bytes.size());
    }
    return orphan;
}

JsonTranscoder::JsonTranscoder() {
    m_codec.setPrettyPrint(false);
    m_codec.setRejectUnknownFields(false);
    m_codec.addTypeHandler<capnp::Data>(m_hex_handler);
}

JsonTranscoder::~JsonTranscoder() = default;

kj::String JsonTranscoder::encodeMessage(const stratum::capnp::StratumMessage::Reader& msg) const {
    return m_codec.encode(msg);
}

void JsonTranscoder::decodeMessage(kj::ArrayPtr<const char> jsonText,
                                   stratum::capnp::StratumMessage::Builder& builder) const {
    m_codec.decode(jsonText, builder);
}

} // namespace stratum_local
