#include "stratum-local/endpoint.h"
#include "stratum-local/inproc_bus.h"
#include "stratum-local/tcp_server.h"
#include "stratum-local/logging.h"

#include <kj/debug.h>
#include <unistd.h>
#include <sys/stat.h>
#include <algorithm>
#include <cctype>
#include <filesystem>

#ifdef STRATUM_LOCAL_ENABLE_TLS
#include <kj/compat/tls.h>
#include <fstream>
#include <sstream>
#include <map>
#include <memory>
#include <mutex>

namespace {
kj::TlsContext& get_default_tls_context() {
    static kj::TlsContext context;
    return context;
}

struct CustomTlsContextEntry {
    std::unique_ptr<kj::TlsCertificate> cert;
    std::unique_ptr<kj::TlsContext> context;
};

kj::TlsContext& get_custom_tls_context(const std::string& ca) {
    static std::mutex s_mutex;
    static std::map<std::string, CustomTlsContextEntry> s_custom_contexts;

    std::lock_guard<std::mutex> lock(s_mutex);
    auto it = s_custom_contexts.find(ca);
    if (it != s_custom_contexts.end()) {
        return *(it->second.context);
    }

    std::string pem_content;
    if (ca.find("-----BEGIN CERTIFICATE-----") != std::string::npos) {
        pem_content = ca;
    } else {
        std::ifstream f(ca);
        if (!f.is_open()) {
            SL_LOG_ERROR("[NET] Could not open pinned TLS CA file: " << ca);
            KJ_FAIL_REQUIRE("Could not open pinned TLS CA file", ca);
        }
        std::stringstream ss;
        ss << f.rdbuf();
        pem_content = ss.str();
        if (pem_content.empty()) {
            SL_LOG_ERROR("[NET] Pinned TLS CA file is empty: " << ca);
            KJ_FAIL_REQUIRE("Pinned TLS CA file is empty", ca);
        }
    }

    CustomTlsContextEntry entry;
    entry.cert = std::make_unique<kj::TlsCertificate>(kj::StringPtr(pem_content.c_str()));
    kj::TlsContext::Options opts;
    opts.useSystemTrustStore = false;
    opts.trustedCertificates = kj::arrayPtr(entry.cert.get(), 1);
    entry.context = std::make_unique<kj::TlsContext>(kj::mv(opts));
    auto [inserted_it, _] = s_custom_contexts.emplace(ca, std::move(entry));
    return *(inserted_it->second.context);
}
} // namespace
#endif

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

    // 0. Process-local KJ TwoWayPipe endpoints (used by sld topologies)
    if (uri.rfind("inproc://", 0) == 0) {
        ep.type = EndpointType::IN_PROCESS;
        ep.host_or_path = uri.substr(9);
        ep.port = 0;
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

    auto extract_query = [&ep](std::string& str) {
        auto qpos = str.find('?');
        if (qpos != std::string::npos) {
            std::string query = str.substr(qpos + 1);
            str = str.substr(0, qpos);
            auto ca_pos = query.find("ca=");
            if (ca_pos != std::string::npos) {
                auto ca_val = query.substr(ca_pos + 3);
                auto amp_pos = ca_val.find('&');
                if (amp_pos != std::string::npos) {
                    ca_val = ca_val.substr(0, amp_pos);
                }
                ep.ca_file = ca_val;
            }
        }
    };

    if (s.rfind("stratum-local+tls://", 0) == 0) {
        effective_default_port = 4332;
        ep.is_tls = true;
        s = s.substr(20);
    } else if (s.rfind("stratum-local+wss://", 0) == 0) {
        effective_default_port = 443;
        ep.is_tls = true;
        s = s.substr(20);
    } else if (s.rfind("stratum-local+ws://", 0) == 0) {
        effective_default_port = 80;
        ep.is_tls = false;
        s = s.substr(19);
    } else if (s.rfind("stratum-local+mcast://", 0) == 0) {
        effective_default_port = 3332;
        ep.is_tls = false;
        s = s.substr(22);
    } else if (s.rfind("stratum-local+tcp://", 0) == 0) {
        effective_default_port = 3332;
        ep.is_tls = false;
        s = s.substr(20);
    } else if (s.rfind("stratum-local://", 0) == 0) {
        effective_default_port = 3332;
        ep.is_tls = false;
        s = s.substr(16);
    } else if (s.rfind("tls://", 0) == 0) {
        effective_default_port = 4332;
        ep.is_tls = true;
        s = s.substr(6);
    } else if (s.rfind("ssl://", 0) == 0) {
        effective_default_port = 4332;
        ep.is_tls = true;
        s = s.substr(6);
    } else if (s.rfind("wss://", 0) == 0) {
        effective_default_port = 443;
        ep.is_tls = true;
        s = s.substr(6);
    } else if (s.rfind("ws://", 0) == 0) {
        effective_default_port = 80;
        ep.is_tls = false;
        s = s.substr(5);
    } else if (s.rfind("tcp://", 0) == 0) {
        ep.is_tls = false;
        s = s.substr(6);
    } else if (s.rfind("stratum+tcp://", 0) == 0) {
        // Legacy SV1 pool schemes used by sl-sv1-upstream and sl-sv1-listener.
        ep.is_tls = false;
        s = s.substr(14);
    } else if (s.rfind("stratum+tls://", 0) == 0) {
        ep.is_tls = true;
        s = s.substr(14);
    } else if (s.rfind("stratum+ssl://", 0) == 0) {
        ep.is_tls = true;
        s = s.substr(14);
    }

    ep.type = EndpointType::TCP;

    // 3. Extract optional query parameters (?ca=...) first before path splitting
    extract_query(s);

    // 4. Extract optional path (e.g. in WebSocket URLs /path)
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
    if (type == EndpointType::IN_PROCESS) {
        return "inproc://" + host_or_path;
    }
    if (type == EndpointType::UNIX_SOCKET) {
        return "unix://" + host_or_path;
    }
    std::string res = is_tls ? "stratum-local+tls://" : "tcp://";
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
        std::string addr_str = (!host_or_path.empty() && host_or_path.front() == '@')
            ? ("unix-abstract:" + host_or_path.substr(1))
            : ("unix:" + host_or_path);
        return context.provider->getNetwork().parseAddress(addr_str.c_str());
    } else {
        return context.provider->getNetwork().parseAddress(host_or_path.c_str(), port);
    }
}

kj::Promise<kj::Own<kj::AsyncIoStream>> Endpoint::connect(kj::AsyncIoContext& context) const {
    if (type == EndpointType::IN_PROCESS) {
        return InProcessBus::instance().connect(host_or_path);
    }
    if (is_tls) {
#ifdef STRATUM_LOCAL_ENABLE_TLS
        std::string host = host_or_path;
        if (!ca_file.empty()) {
            return resolve(context).then([host, ca = ca_file](kj::Own<kj::NetworkAddress> addr) {
                auto& ctx = get_custom_tls_context(ca);
                auto tls_addr = ctx.wrapAddress(kj::mv(addr), host);
                return tls_addr->connect();
            });
        }

        return resolve(context).then([host](kj::Own<kj::NetworkAddress> addr) {
            auto tls_addr = get_default_tls_context().wrapAddress(kj::mv(addr), host);
            return tls_addr->connect();
        });
#else
        return kj::Promise<kj::Own<kj::AsyncIoStream>>(
            KJ_EXCEPTION(UNIMPLEMENTED,
                "Native TLS client support is disabled in this build. "
                "Rebuild with -DENABLE_TLS=ON or connect via plaintext."));
#endif
    }

    return resolve(context).then([](kj::Own<kj::NetworkAddress> addr) {
        return addr->connect();
    });
}

kj::Promise<kj::Own<kj::ConnectionReceiver>> Endpoint::listen(
    kj::AsyncIoContext& context,
    bool reuse_port) const {
    if (type == EndpointType::IN_PROCESS) {
        return InProcessBus::instance().listen(host_or_path);
    }
    if (type == EndpointType::TCP && reuse_port) {
        return create_reuseport_listener(*context.lowLevelProvider, host_or_path, port);
    }
    const bool filesystem_socket =
        type == EndpointType::UNIX_SOCKET && !host_or_path.empty() && host_or_path.front() != '@';
    if (filesystem_socket) {
        std::filesystem::path sock_path(host_or_path);
        if (sock_path.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(sock_path.parent_path(), ec);
        }
        // Clean up stale socket file if it exists
        unlink(host_or_path.c_str());
    }
    const std::string sock_path = host_or_path;
    return resolve(context).then([sock_path, filesystem_socket](kj::Own<kj::NetworkAddress> addr) {
        auto receiver = addr->listen();
        if (filesystem_socket) {
            // BIP Appendix A.2: restrict filesystem Unix sockets to owner/group (0660).
            chmod(sock_path.c_str(), 0660);
        }
        return receiver;
    });
}

} // namespace stratum_local
