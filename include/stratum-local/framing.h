#pragma once

#include "stratum-local/common.h"
#include "stratum-local/job_buffer.h"
#include "stratum-local/message_validator.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>

#include <string>
#include <vector>
#include <functional>
#include <type_traits>
#include <memory>

namespace stratum_local {

class StratumServer;
using StratumTcpServer = StratumServer;

// ==============================================================================
// 1. Fundamental Stream I/O
// ==============================================================================

/**
 * Reads exactly `bytes` into `buffer` from `stream`.
 * Throws KJ_EXCEPTION(DISCONNECTED) if stream reaches EOF before reading `bytes`.
 */
kj::Promise<void> readExact(kj::AsyncInputStream& stream, void* buffer, size_t bytes);

/**
 * Serializes a Cap'n Proto MessageBuilder into a shared, immutable byte buffer
 * suitable for zero-copy fan-out across TCP, TLS, Unix, UDP, and WebSocket transports.
 */
JobBuffer serializeCapnpMessage(::capnp::MessageBuilder& msg);

/**
 * Writes an unpacked single-segment Cap'n Proto message buffer directly to `stream`
 * (no outer length prefix; the 8-byte Cap'n Proto stream header carries the length).
 */
kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, const void* data, size_t size);

/**
 * Serializes and writes a Cap'n Proto MessageBuilder as a framed message to `stream`.
 */
kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, ::capnp::MessageBuilder& msg);

/**
 * Writes a Cap'n Proto word array as a framed message to `stream`.
 */
kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, kj::ArrayPtr<const ::capnp::word> words);

// ==============================================================================
// 2. Framed Message Reception
// ==============================================================================

/**
 * Validates an already-read 8-byte Cap'n Proto stream header (`num_segs - 1 == 0`,
 * `seg0_words > 0`, `8 + 8 * seg0_words <= max_size`) and reads Segment 0 from `stream`.
 */
kj::Promise<kj::Array<::capnp::word>> readFrameBody(
    kj::AsyncInputStream& stream,
    const uint8_t hdr[8],
    size_t max_size = MAX_FRAME_SIZE);

/**
 * Reads a single unpacked single-segment Cap'n Proto word array from `stream`.
 * Reads the 8-byte Cap'n Proto stream header first and enforces `num_segs - 1 == 0`,
 * `seg0_words > 0`, and `8 + 8 * seg0_words <= max_size` before allocating or reading Segment 0.
 */
kj::Promise<kj::Array<::capnp::word>> readFrame(kj::AsyncInputStream& stream, size_t max_size = MAX_FRAME_SIZE);

// ==============================================================================
// 3. Upstream Client Registration Handshake
// ==============================================================================

struct UpstreamSessionInfo {
    std::string server_identity;
    std::string server_agent;
    std::vector<uint8_t> session_extranonce;
    uint32_t network_magic{0};
};

struct UpstreamRegistrationConfig {
    std::string user_identity;
    uint64_t nominal_hashrate{0};
    std::string user_agent;
    uint32_t expected_magic{0};
};

/**
 * Performs client registration handshake with an upstream Stratum Local server.
 * 1. Sends RegisterRequest
 * 2. Reads RegisterResponse frame
 * 3. Validates response via MessageValidator::validateRegisterResponse
 * 4. Checks expected magic (if non-zero)
 * 5. Logs standardized registration banner
 * Returns UpstreamSessionInfo on success; throws kj::Exception on failure.
 */
kj::Promise<UpstreamSessionInfo> performUpstreamRegistration(
    kj::AsyncIoStream& stream,
    const std::string& upstream_name,
    const UpstreamRegistrationConfig& config);

// ==============================================================================
// 4. Framed Message Loop
// ==============================================================================

/**
 * Continuously reads framed messages from `stream`, validates them via MessageValidator::validateReader,
 * and passes the validated StratumMessage::Reader to `on_msg`.
 * Terminates with DISCONNECTED on invalid frames so the connection is closed (BIP §1.2).
 * Exits when `should_run()` returns false or when stream disconnects/fails.
 */
template <typename OnMessageFunc>
kj::Promise<void> runFramedMessageLoop(
    kj::AsyncInputStream& stream,
    std::string_view component_tag,
    std::function<bool()> should_run,
    OnMessageFunc on_msg) {

    if (should_run && !should_run()) {
        return kj::READY_NOW;
    }

    return readFrame(stream).then([&stream, tag = std::string(component_tag), should_run, on_msg = std::move(on_msg)](kj::Array<::capnp::word> words) mutable -> kj::Promise<void> {
        ::capnp::FlatArrayMessageReader reader(words);
        stratum::capnp::StratumMessage::Reader msg;
        std::string err;
        if (!MessageValidator::validateReader(reader, msg, err, /*allow_unknown_union_tag=*/true)) {
            SL_LOG_ERROR("[UPSTREAM] " << tag << " rejecting invalid message and closing connection: " << err);
            return KJ_EXCEPTION(DISCONNECTED, "Invalid upstream message: " + err);
        }

        if constexpr (std::is_same_v<std::invoke_result_t<OnMessageFunc, const stratum::capnp::StratumMessage::Reader&>, kj::Promise<void>>) {
            return on_msg(msg).then([&stream, tag, should_run, on_msg = std::move(on_msg)]() mutable {
                return runFramedMessageLoop(stream, tag, should_run, std::move(on_msg));
            });
        } else {
            on_msg(msg);
            return runFramedMessageLoop(stream, tag, should_run, std::move(on_msg));
        }
    });
}

// ==============================================================================
// 5. Downstream Server Accept Loop
// ==============================================================================

/**
 * Continuously accepts incoming client connections from `receiver` and passes them to `server.acceptSession()`.
 * If `tasks` is provided, accepted sessions are managed within the TaskSet; otherwise detached.
 */
kj::Promise<void> runServerAcceptLoop(kj::ConnectionReceiver& receiver, StratumServer& server, kj::TaskSet* tasks = nullptr);

} // namespace stratum_local
