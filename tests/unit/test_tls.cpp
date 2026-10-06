#include "stratum-local/tls.h"
#include "stratum-local/tcp_server.h"
#include "proto/stratum.capnp.h"

#include <kj/async-io.h>
#include <capnp/message.h>
#include <capnp/serialize.h>

#include <arpa/inet.h>
#include <cassert>
#include <fstream>
#include <iostream>
#include <filesystem>

namespace {

kj::Promise<void> readExact(kj::AsyncInputStream& stream, uint8_t* buffer, size_t remaining) {
    return stream.read(buffer, 1, remaining).then([&stream, buffer, remaining](size_t amount) mutable -> kj::Promise<void> {
        if (amount == 0) {
            return KJ_EXCEPTION(DISCONNECTED, "Peer disconnected");
        }
        if (amount >= remaining) {
            return kj::READY_NOW;
        }
        return readExact(stream, buffer + amount, remaining - amount);
    });
}

} // anonymous namespace

void test_tls_credentials() {
    std::cout << "[RUN] test_tls_credentials..." << std::endl;

    // 1. Ephemeral self-signed generation
    stratum_local::ServerConfig config_ephemeral;
    stratum_local::TlsCredentials creds;
    std::string err;
    bool ok = stratum_local::setup_tls_credentials(config_ephemeral, creds, err);
    assert(ok);
    assert(creds.is_self_signed);
    assert(creds.cert_pem.find("-----BEGIN CERTIFICATE-----") != std::string::npos);
    assert(creds.key_pem.find("-----BEGIN PRIVATE KEY-----") != std::string::npos);
    assert(creds.fingerprint_sha256.starts_with("SHA256:"));

    // 2. File-based loading
    std::string cert_file = "/tmp/stratum_local_test_cert.pem";
    std::string key_file = "/tmp/stratum_local_test_key.pem";

    {
        std::ofstream c_out(cert_file);
        c_out << creds.cert_pem;
        std::ofstream k_out(key_file);
        k_out << creds.key_pem;
    }

    stratum_local::ServerConfig config_file;
    config_file.tls_cert_path = cert_file;
    config_file.tls_key_path = key_file;

    stratum_local::TlsCredentials creds_file;
    ok = stratum_local::setup_tls_credentials(config_file, creds_file, err);
    assert(ok);
    assert(!creds_file.is_self_signed);
    assert(creds_file.cert_pem == creds.cert_pem);
    assert(creds_file.key_pem == creds.key_pem);
    assert(creds_file.fingerprint_sha256 == creds.fingerprint_sha256);

    std::filesystem::remove(cert_file);
    std::filesystem::remove(key_file);

    std::cout << "[PASS] test_tls_credentials" << std::endl;
}

void test_tls_server_connection() {
    std::cout << "[RUN] test_tls_server_connection..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;
    auto& network = io_context.provider->getNetwork();

    stratum_local::ServerConfig config;
    stratum_local::TlsCredentials creds;
    std::string err;
    bool ok = stratum_local::setup_tls_credentials(config, creds, err);
    assert(ok);

    stratum_local::StratumTlsServerContext tlsServerContext(creds);

    const uint16_t port = 18339;
    stratum_local::StratumTcpServer server(port);

    auto addr = network.parseAddress("127.0.0.1", port).wait(waitScope);
    auto rawListener = addr->listen();
    auto tlsListener = tlsServerContext.wrapPort(kj::mv(rawListener));

    struct AcceptLoop {
        kj::ConnectionReceiver& listener;
        stratum_local::StratumTcpServer& srv;
        kj::Promise<void> loop() {
            return listener.accept().then([this](kj::Own<kj::AsyncIoStream> stream) mutable {
                srv.acceptSession(kj::mv(stream)).detach([](kj::Exception&&) {});
                return loop();
            });
        }
    };
    auto acceptLoop = kj::heap<AcceptLoop>(AcceptLoop{*tlsListener, server});
    auto acceptPromise = acceptLoop->loop().eagerlyEvaluate([](kj::Exception&&) {}).attach(kj::mv(acceptLoop));

    // Connect client over TLS
    kj::TlsCertificate clientTrust(kj::StringPtr(creds.cert_pem.data(), creds.cert_pem.size()));
    kj::TlsContext::Options clientOptions;
    clientOptions.useSystemTrustStore = false;
    clientOptions.trustedCertificates = kj::arrayPtr(&clientTrust, 1);
    kj::TlsContext clientTls(kj::mv(clientOptions));

    auto clientRawStream = network.parseAddress("127.0.0.1", port).wait(waitScope)->connect().wait(waitScope);
    auto clientTlsStream = clientTls.wrapClient(kj::mv(clientRawStream), "localhost").wait(waitScope);

    // 1. Client transmits framed RegisterRequest over TLS
    {
        ::capnp::MallocMessageBuilder reg_msg;
        auto root = reg_msg.initRoot<stratum::capnp::StratumMessage>();
        auto req = root.initRegisterRequest();
        req.setUserIdentity("tls_miner_01");
        req.setNominalHashRate(1000000000000ULL);
        req.setUserAgent("Bitaxe Supra TLS");

        auto words = capnp::messageToFlatArray(reg_msg);
        auto bytes = words.asBytes();
        uint32_t len = static_cast<uint32_t>(bytes.size());
        uint32_t len_be = htonl(len);

        clientTlsStream->write(&len_be, 4).wait(waitScope);
        clientTlsStream->write(bytes.begin(), bytes.size()).wait(waitScope);

        // 2. Client receives framed RegisterResponse over TLS
        uint8_t resp_len_buf[4];
        readExact(*clientTlsStream, resp_len_buf, 4).wait(waitScope);
        uint32_t resp_len = ntohl(*reinterpret_cast<uint32_t*>(resp_len_buf));
        assert(resp_len > 0);

        auto resp_words = kj::heapArray<capnp::word>(resp_len / sizeof(capnp::word));
        readExact(*clientTlsStream, reinterpret_cast<uint8_t*>(resp_words.begin()), resp_len).wait(waitScope);

        capnp::FlatArrayMessageReader reg_reader(resp_words);
        auto reg_msg_read = reg_reader.getRoot<stratum::capnp::StratumMessage>();
        assert(reg_msg_read.isRegisterResponse());
        auto reg_resp = reg_msg_read.getRegisterResponse();
        assert(reg_resp.getStatus() == stratum::capnp::RegisterStatus::ACCEPTED);
        assert(reg_resp.getServerAgent() == "stratum-locald/0.1.0");
        assert(reg_resp.getSessionId() == 1);
        std::cout << "  [PASS] TLS Client received RegisterResponse (session=" << reg_resp.getSessionId() << ")" << std::endl;
    }

    assert(server.activeClientCount() == 1);
    std::cout << "[PASS] test_tls_server_connection" << std::endl;
}

int main() {
    test_tls_credentials();
    test_tls_server_connection();
    std::cout << "All TLS unit tests passed!" << std::endl;
    return 0;
}
