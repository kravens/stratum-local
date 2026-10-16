#pragma once

#include <kj/async-io.h>
#include <string>
#include <cstdint>

namespace stratum_local {

enum class EndpointType {
    TCP,
    UNIX_SOCKET,
};

struct Endpoint {
    EndpointType type{EndpointType::TCP};
    std::string host_or_path{"127.0.0.1"};
    uint16_t port{4331};

    /**
     * Parses URI strings into an Endpoint.
     * Supported formats:
     *   "tcp://127.0.0.1:4331"      -> TCP 127.0.0.1:4331
     *   "127.0.0.1:4331"            -> TCP 127.0.0.1:4331
     *   "0.0.0.0:3333"              -> TCP 0.0.0.0:3333
     *   ":4331"                     -> TCP default_host:4331
     *   "unix:///tmp/mining.sock"   -> UNIX_SOCKET /tmp/mining.sock
     *   "unix:/tmp/mining.sock"     -> UNIX_SOCKET /tmp/mining.sock
     *   "/tmp/mining.sock"          -> UNIX_SOCKET /tmp/mining.sock (starts with /)
     *   "./mining.sock"             -> UNIX_SOCKET ./mining.sock (starts with .)
     */
    static Endpoint parse(
        const std::string& uri,
        uint16_t default_port = 4331,
        const std::string& default_host = "127.0.0.1");

    std::string to_string() const;

    /**
     * Resolves the Endpoint to a kj::NetworkAddress.
     */
    kj::Promise<kj::Own<kj::NetworkAddress>> resolve(kj::AsyncIoContext& context) const;

    /**
     * Connects asynchronously to this endpoint as a client.
     */
    kj::Promise<kj::Own<kj::AsyncIoStream>> connect(kj::AsyncIoContext& context) const;

    /**
     * Listens asynchronously on this endpoint as a server receiver.
     */
    kj::Promise<kj::Own<kj::ConnectionReceiver>> listen(kj::AsyncIoContext& context) const;
};

} // namespace stratum_local
