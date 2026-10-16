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

    if (uri.front() == '/' || uri.front() == '.') {
        ep.type = EndpointType::UNIX_SOCKET;
        ep.host_or_path = uri;
        ep.port = 0;
        return ep;
    }

    std::string s = uri;
    if (s.rfind("tcp://", 0) == 0) {
        s = s.substr(6);
    }

    ep.type = EndpointType::TCP;
    auto colon = s.rfind(':');
    if (colon != std::string::npos) {
        std::string host_part = s.substr(0, colon);
        std::string port_part = s.substr(colon + 1);

        ep.host_or_path = host_part.empty() ? default_host : host_part;
        try {
            ep.port = static_cast<uint16_t>(std::stoul(port_part));
        } catch (...) {
            ep.port = default_port;
        }
    } else {
        // No colon: check if string is pure number (just a port)
        if (!s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); })) {
            ep.host_or_path = default_host;
            try {
                ep.port = static_cast<uint16_t>(std::stoul(s));
            } catch (...) {
                ep.port = default_port;
            }
        } else {
            ep.host_or_path = s;
            ep.port = default_port;
        }
    }

    return ep;
}

std::string Endpoint::to_string() const {
    if (type == EndpointType::UNIX_SOCKET) {
        return "unix://" + host_or_path;
    }
    return "tcp://" + host_or_path + ":" + std::to_string(port);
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
