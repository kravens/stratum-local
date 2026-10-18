#include "stratum-local/endpoint.h"
#include "stratum-local/logging.h"

#include <unistd.h>
#include <algorithm>
#include <cctype>

namespace stratum_local {

Endpoint Endpoint::parse(
    const std::string& uri,
    uint16_t default_port,
    const std::string& default_host) {

    Endpoint ep;
    if (uri.empty()) {
        ep.type = EndpointType::TCP;
        ep.host_or_path = default_host;
        ep.port = default_port;
        return ep;
    }

    // 1. Unix domain sockets (BIP Appendix A.3 & standard POSIX / abstract paths)
    if (uri.rfind("stratum-local+unix://", 0) == 0) {
        ep.type = EndpointType::UNIX_SOCKET;
        ep.host_or_path = uri.substr(21);
        ep.port = 0;
        return ep;
    }

    if (uri.rfind("unix://", 0) == 0) {
        ep.type = EndpointType::UNIX_SOCKET;
        ep.host_or_path = uri.substr(7);
        ep.port = 0;
        return ep;
    }

    if (uri.rfind("unix:", 0) == 0) {
        ep.type = EndpointType::UNIX_SOCKET;
        ep.host_or_path = uri.substr(5);
        ep.port = 0;
        return ep;
    }

    if (uri.front() == '/' || uri.front() == '.' || uri.front() == '@') {
        ep.type = EndpointType::UNIX_SOCKET;
        ep.host_or_path = uri;
        ep.port = 0;
        return ep;
    }

    // 2. Network URI schemes (BIP Appendix A.0)
    std::string s = uri;
    uint16_t effective_default_port = default_port;

    if (s.rfind("stratum-local+tls://", 0) == 0) {
        effective_default_port = 4332;
        s = s.substr(20);
    } else if (s.rfind("stratum-local+tcps://", 0) == 0) {
        effective_default_port = 4332;
        s = s.substr(21);
    } else if (s.rfind("stratum-local+wss://", 0) == 0) {
        effective_default_port = 443;
        s = s.substr(20);
    } else if (s.rfind("stratum-local+ws://", 0) == 0) {
        effective_default_port = 80;
        s = s.substr(19);
    } else if (s.rfind("stratum-local+mcast://", 0) == 0) {
        effective_default_port = 3332;
        s = s.substr(22);
    } else if (s.rfind("stratum-local+tcp://", 0) == 0) {
        effective_default_port = 3332;
        s = s.substr(20);
    } else if (s.rfind("stratum-local://", 0) == 0) {
        effective_default_port = 3332;
        s = s.substr(16);
    } else if (s.rfind("tcp://", 0) == 0) {
        s = s.substr(6);
    }

    ep.type = EndpointType::TCP;

    // 3. Extract optional path (e.g. in WebSocket URLs /path)
    auto slash = s.find('/');
    if (slash != std::string::npos) {
        ep.path = s.substr(slash);
        s = s.substr(0, slash);
    }

    // 4. Extract optional user identifier [user@]
    auto at = s.find('@');
    if (at != std::string::npos) {
        ep.user = s.substr(0, at);
        s = s.substr(at + 1);
    }

    // 5. Host and port extraction (handling IPv6 [::1]:port and standard host:port)
    if (!s.empty() && s.front() == '[') {
        auto close_bracket = s.find(']');
        if (close_bracket != std::string::npos) {
            ep.host_or_path = s.substr(1, close_bracket - 1);
            if (close_bracket + 1 < s.size() && s[close_bracket + 1] == ':') {
                try {
                    ep.port = static_cast<uint16_t>(std::stoul(s.substr(close_bracket + 2)));
                } catch (...) {
                    ep.port = effective_default_port;
                }
            } else {
                ep.port = effective_default_port;
            }
            return ep;
        }
    }

    auto colon = s.rfind(':');
    if (colon != std::string::npos) {
        std::string host_part = s.substr(0, colon);
        std::string port_part = s.substr(colon + 1);

        ep.host_or_path = host_part.empty() ? default_host : host_part;
        try {
            ep.port = static_cast<uint16_t>(std::stoul(port_part));
        } catch (...) {
            ep.port = effective_default_port;
        }
    } else {
        // No colon: check if string is pure number (just a port)
        if (!s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); })) {
            ep.host_or_path = default_host;
            try {
                ep.port = static_cast<uint16_t>(std::stoul(s));
            } catch (...) {
                ep.port = effective_default_port;
            }
        } else {
            ep.host_or_path = s.empty() ? default_host : s;
            ep.port = effective_default_port;
        }
    }

    return ep;
}

std::string Endpoint::to_string() const {
    if (type == EndpointType::UNIX_SOCKET) {
        return "unix://" + host_or_path;
    }
    std::string res = "tcp://";
    if (!user.empty()) {
        res += user + "@";
    }
    res += host_or_path + ":" + std::to_string(port);
    if (!path.empty()) {
        res += path;
    }
    return res;
}

kj::Promise<kj::Own<kj::NetworkAddress>> Endpoint::resolve(kj::AsyncIoContext& context) const {
    if (type == EndpointType::UNIX_SOCKET) {
        std::string addr_str = "unix:" + host_or_path;
        return context.provider->getNetwork().parseAddress(addr_str.c_str());
    } else {
        return context.provider->getNetwork().parseAddress(host_or_path.c_str(), port);
    }
}

kj::Promise<kj::Own<kj::AsyncIoStream>> Endpoint::connect(kj::AsyncIoContext& context) const {
    return resolve(context).then([](kj::Own<kj::NetworkAddress> addr) {
        return addr->connect();
    });
}

kj::Promise<kj::Own<kj::ConnectionReceiver>> Endpoint::listen(kj::AsyncIoContext& context) const {
    if (type == EndpointType::UNIX_SOCKET) {
        // Clean up stale socket file if it exists
        unlink(host_or_path.c_str());
    }
    return resolve(context).then([](kj::Own<kj::NetworkAddress> addr) {
        return addr->listen();
    });
}

} // namespace stratum_local
