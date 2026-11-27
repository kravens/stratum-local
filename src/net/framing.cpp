#include "stratum-local/framing.h"
#include "stratum-local/tcp_server.h"

#include <cstring>
#include <arpa/inet.h>

namespace stratum_local {

kj::Promise<void> readExact(kj::AsyncInputStream& stream, void* buffer, size_t remaining) {
    uint8_t* ptr = static_cast<uint8_t*>(buffer);
    return stream.read(ptr, 1, remaining).then([&stream, ptr, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Stream disconnected unexpectedly");
        }
        if (amount >= remaining) {
            return kj::READY_NOW;
        }
        return readExact(stream, ptr + amount, remaining - amount);
    });
}

kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, const void* data, size_t size) {
    uint32_t len_be = htonl(static_cast<uint32_t>(size));
    auto buffer = kj::heapArray<uint8_t>(4 + size);
    std::memcpy(buffer.begin(), &len_be, 4);
    std::memcpy(buffer.begin() + 4, data, size);

    auto slice = buffer.asPtr();
    return stream.write(slice.begin(), slice.size()).attach(kj::mv(buffer));
}

kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, ::capnp::MessageBuilder& msg) {
    auto words = ::capnp::messageToFlatArray(msg);
    auto bytes = words.asBytes();
    return writeFrame(stream, bytes.begin(), bytes.size());
}

kj::Promise<void> writeFrame(kj::AsyncOutputStream& stream, kj::ArrayPtr<const ::capnp::word> words) {
    auto bytes = words.asBytes();
    return writeFrame(stream, bytes.begin(), bytes.size());
}

kj::Promise<kj::Array<::capnp::word>> readFrame(kj::AsyncInputStream& stream, size_t max_size) {
    auto len_buf = kj::heapArray<uint8_t>(4);
    auto len_ptr = len_buf.begin();
    return readExact(stream, len_ptr, 4).then([&stream, len_buf = kj::mv(len_buf), max_size]() mutable -> kj::Promise<kj::Array<::capnp::word>> {
        uint32_t length = ntohl(*reinterpret_cast<const uint32_t*>(len_buf.begin()));
        if (length == 0 || length > max_size || length % sizeof(::capnp::word) != 0) {
            return KJ_EXCEPTION(FAILED, "Invalid frame length");
        }
        size_t word_count = length / sizeof(::capnp::word);
        auto words = kj::heapArray<::capnp::word>(word_count);
        auto bytes_ptr = reinterpret_cast<uint8_t*>(words.begin());
        return readExact(stream, bytes_ptr, length).then([words = kj::mv(words)]() mutable -> kj::Promise<kj::Array<::capnp::word>> {
            std::string seg_err;
            if (!MessageValidator::validateSingleSegmentWords(words.asPtr(), seg_err)) {
                return KJ_EXCEPTION(FAILED, seg_err.c_str());
            }
            return kj::mv(words);
        });
    });
}

kj::Promise<UpstreamSessionInfo> performUpstreamRegistration(
    kj::AsyncIoStream& stream,
    const std::string& upstream_name,
    const UpstreamRegistrationConfig& config) {

    // 1. Build RegisterRequest
    ::capnp::MallocMessageBuilder reg_msg;
    auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
    auto req = root.initRegisterRequest();
    req.setUserIdentity(config.user_identity);
    req.setNominalHashRate(config.nominal_hashrate);
    req.setUserAgent(config.user_agent);

    return writeFrame(stream, reg_msg)
        .then([&stream]() {
            return readFrame(stream);
        })
        .then([upstream_name, config](kj::Array<::capnp::word> words) -> kj::Promise<UpstreamSessionInfo> {
            ::capnp::FlatArrayMessageReader reader(words);
            auto msg = reader.getRoot<stratum::capnp::StratumMessage>();
            if (!msg.isRegisterResponse()) {
                return KJ_EXCEPTION(FAILED, "Expected RegisterResponse from upstream");
            }
            auto resp = msg.getRegisterResponse();
            ValidatedRegisterResponse vrr;
            std::string val_err;
            if (!MessageValidator::validateRegisterResponse(resp, vrr, val_err)) {
                SL_LOG_ERROR("[UPSTREAM] " << upstream_name << " invalid RegisterResponse: " << val_err);
                return KJ_EXCEPTION(FAILED, val_err.c_str());
            }

            if (vrr.status != stratum::capnp::RegisterStatus::ACCEPTED) {
                SL_LOG_WARN("[UPSTREAM] " << upstream_name << " registration rejected: " << vrr.reject_reason);
                return KJ_EXCEPTION(FAILED, "Upstream registration rejected");
            }

            if (config.expected_magic != 0 && vrr.network_magic != config.expected_magic) {
                SL_LOG_ERROR("[UPSTREAM] " << upstream_name << " networkMagic mismatch: expected 0x"
                             << std::hex << config.expected_magic << " but upstream returned 0x"
                             << vrr.network_magic << std::dec << ". Rejecting upstream connection.");
                return KJ_EXCEPTION(FAILED, "Upstream networkMagic mismatch");
            }

            UpstreamSessionInfo info;
            info.server_identity = std::move(vrr.server_identity);
            info.server_agent = std::move(vrr.server_agent);
            info.session_extranonce = std::move(vrr.session_extranonce);
            info.network_magic = vrr.network_magic;

            SL_LOG_INFO("[UPSTREAM] Registered: peer=" << upstream_name
                        << " identity=" << sanitize_log_field(info.server_identity.empty() ? "-" : info.server_identity)
                        << " agent=" << sanitize_log_field(info.server_agent.empty() ? "-" : info.server_agent)
                        << " magic=0x" << std::hex << info.network_magic << std::dec
                        << " extranonce=" << to_hex(info.session_extranonce));

            return info;
        });
}

kj::Promise<void> runServerAcceptLoop(kj::ConnectionReceiver& receiver, StratumServer& server, kj::TaskSet* tasks) {
    return receiver.accept().then([&receiver, &server, tasks](kj::Own<kj::AsyncIoStream> client_stream) mutable {
        auto promise = server.acceptSession(kj::mv(client_stream));
        if (tasks != nullptr) {
            tasks->add(kj::mv(promise));
        } else {
            promise.detach([](kj::Exception&&) {});
        }
        return runServerAcceptLoop(receiver, server, tasks);
    });
}

} // namespace stratum_local
