#pragma once

#include "stratum-local/config.h"

#include <kj/compat/tls.h>
#include <string>
#include <memory>

namespace stratum_local {

struct TlsCredentials {
    std::string cert_pem;
    std::string key_pem;
    std::string fingerprint_sha256;
    bool is_self_signed{false};
};

/**
 * Loads certificate and private key from files specified in config,
 * or generates an ephemeral self-signed RSA-2048 certificate and private key
 * if none are specified.
 */
bool setup_tls_credentials(
    const ServerConfig& config,
    TlsCredentials& creds,
    std::string& err_msg
);

/**
 * Encapsulates a kj::TlsContext configured for server mode
 * (stratum+tcps://, port 8337).
 */
class StratumTlsServerContext {
public:
    explicit StratumTlsServerContext(const TlsCredentials& creds);
    ~StratumTlsServerContext() = default;

    StratumTlsServerContext(const StratumTlsServerContext&) = delete;
    StratumTlsServerContext& operator=(const StratumTlsServerContext&) = delete;
    StratumTlsServerContext(StratumTlsServerContext&&) = default;
    StratumTlsServerContext& operator=(StratumTlsServerContext&&) = default;

    // Upgrades a connection receiver to automatically complete TLS server handshakes
    kj::Own<kj::ConnectionReceiver> wrapPort(kj::Own<kj::ConnectionReceiver> port);

    // Upgrades an accepted stream to a TLS stream
    kj::Promise<kj::Own<kj::AsyncIoStream>> wrapServer(kj::Own<kj::AsyncIoStream> stream);

private:
    kj::TlsPrivateKey m_private_key;
    kj::TlsCertificate m_certificate;
    kj::TlsKeypair m_keypair;
    kj::TlsContext m_tls_context;
};

} // namespace stratum_local
