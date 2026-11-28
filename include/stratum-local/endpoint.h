#pragma once

#include <kj/async-io.h>
#include <string>
#include <cstdint>

namespace stratum_local {

enum class EndpointType {
    TCP,
    UNIX_SOCKET,
    IN_PROCESS,
};

struct Endpoint {
    EndpointType type{EndpointType::TCP};
    std::string host_or_path{"127.0.0.1"};
    uint16_t port{3332};
    std::string user;
    std::string path;
    bool is_tls{false};
    std::string ca_file;

    /**
     * Parses URI strings into an Endpoint conforming to Stratum Local (Appendix A.0).
     * Supported formats:
     *   "stratum-local://[user@]host[:port]"       -> TCP host:3332
     *   "stratum-local+tcp://[user@]host[:port]"   -> TCP host:3332
     *   "stratum-local+tls://[user@]host[:port]"   -> TCP host:4332
     *   "stratum-local+mcast://group[:port]"       -> TCP host:3332
     *   "stratum-local+ws://host[:port][/path]"    -> TCP host:80, path
     *   "stratum-local+wss://host[:port][/path]"   -> TCP host:443, path
     *   "stratum-local+unix:///path/to/socket"     -> UNIX_SOCKET /path/to/socket
     *   "stratum-local+unix://@sl-server"         -> UNIX_SOCKET @sl-server
     *   "tcp://127.0.0.1:3332"                     -> TCP 127.0.0.1:3332
     *   "127.0.0.1:3332"                           -> TCP 127.0.0.1:3332
     *   ":3332"                                    -> TCP default_host:3332
     *   "unix:///tmp/mining.sock"                  -> UNIX_SOCKET /tmp/mining.sock
     *   "unix:/tmp/mining.sock"                    -> UNIX_SOCKET /tmp/mining.sock
     *   "/tmp/mining.sock"                         -> UNIX_SOCKET /tmp/mining.sock
     *   "./mining.sock"                            -> UNIX_SOCKET ./mining.sock
     */
    static Endpoint parse(
        const std::string& uri,
        uint16_t default_port = 3332,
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
     * When `reuse_port` is true on a TCP endpoint, binds with SO_REUSEPORT so
     * multiple processes or worker threads can share the same host:port.
     */
    kj::Promise<kj::Own<kj::ConnectionReceiver>> listen(
        kj::AsyncIoContext& context,
        bool reuse_port = false) const;
};

} // namespace stratum_local
