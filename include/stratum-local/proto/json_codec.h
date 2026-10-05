#pragma once

#include <capnp/compat/json.h>
#include <capnp/message.h>
#include <kj/string.h>
#include <string>
#include <vector>

#include "stratum.capnp.h"

namespace stratum_local {

/**
 * @brief Utility functions for consensus byte-order hex encoding/decoding.
 */
std::string to_hex_string(kj::ArrayPtr<const kj::byte> bytes);
std::vector<uint8_t> from_hex_string(kj::ArrayPtr<const char> hex);

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#endif

/**
 * @brief Cap'n Proto JSON type handler for capnp::Data.
 * Serializes and deserializes binary byte slices as lowercase hexadecimal
 * strings without '0x' prefix in consensus wire byte order.
 */
class HexDataHandler : public capnp::JsonCodec::Handler<capnp::Data> {
public:
    void encode(const capnp::JsonCodec& codec, capnp::Data::Reader input,
                capnp::JsonValue::Builder output) const override;

    capnp::Orphan<capnp::Data> decode(const capnp::JsonCodec& codec,
                                      capnp::JsonValue::Reader input,
                                      capnp::Orphanage orphanage) const override;
};

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

/**
 * @brief Bidirectional Cap'n Proto <-> JSON transcoder.
 * Wraps capnp::JsonCodec with registered HexDataHandler, minimal whitespace,
 * and support for ignoring non-normative downstream _meta properties on input.
 */
class JsonTranscoder {
public:
    JsonTranscoder();
    ~JsonTranscoder();

    // Disable copy, allow move
    JsonTranscoder(const JsonTranscoder&) = delete;
    JsonTranscoder& operator=(const JsonTranscoder&) = delete;
    JsonTranscoder(JsonTranscoder&&) = default;
    JsonTranscoder& operator=(JsonTranscoder&&) = default;

    /**
     * @brief Losslessly encode a canonical StratumMessage reader to JSON text.
     */
    kj::String encodeMessage(const stratum::capnp::StratumMessage::Reader& msg) const;

    /**
     * @brief Losslessly decode JSON text into a StratumMessage builder.
     */
    void decodeMessage(kj::ArrayPtr<const char> jsonText,
                       stratum::capnp::StratumMessage::Builder& builder) const;

private:
    HexDataHandler m_hex_handler;
    capnp::JsonCodec m_codec;
};

} // namespace stratum_local
