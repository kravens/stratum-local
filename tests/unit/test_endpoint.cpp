#include "stratum-local/endpoint.h"
#include <kj/async-io.h>
#include <iostream>
#include <cassert>
#include <cstring>
#include <unistd.h>

using namespace stratum_local;

void test_endpoint_parsing() {
    std::cout << "[RUN] test_endpoint_parsing..." << std::endl;

    // 1. TCP default parsing
    {
        auto ep = Endpoint::parse("127.0.0.1:4331");
        assert(ep.type == EndpointType::TCP);
        assert(ep.host_or_path == "127.0.0.1");
        assert(ep.port == 4331);
        assert(ep.to_string() == "tcp://127.0.0.1:4331");
    }

    // 2. TCP with scheme
    {
        auto ep = Endpoint::parse("tcp://0.0.0.0:3333");
        assert(ep.type == EndpointType::TCP);
        assert(ep.host_or_path == "0.0.0.0");
        assert(ep.port == 3333);
        assert(ep.to_string() == "tcp://0.0.0.0:3333");
    }

    // 3. Port only
    {
        auto ep = Endpoint::parse("5555", 4331, "192.168.1.1");
        assert(ep.type == EndpointType::TCP);
        assert(ep.host_or_path == "192.168.1.1");
        assert(ep.port == 5555);
    }

    // 4. Unix domain socket with unix:// scheme
    {
        auto ep = Endpoint::parse("unix:///tmp/test_mining.sock");
        assert(ep.type == EndpointType::UNIX_SOCKET);
        assert(ep.host_or_path == "/tmp/test_mining.sock");
        assert(ep.port == 0);
        assert(ep.to_string() == "unix:///tmp/test_mining.sock");
    }

    // 5. Unix domain socket starting with slash
    {
        auto ep = Endpoint::parse("/run/bitcoin/mining.sock");
        assert(ep.type == EndpointType::UNIX_SOCKET);
        assert(ep.host_or_path == "/run/bitcoin/mining.sock");
        assert(ep.to_string() == "unix:///run/bitcoin/mining.sock");
    }

    // 6. Unix domain socket starting with dot
    {
        auto ep = Endpoint::parse("./local.sock");
        assert(ep.type == EndpointType::UNIX_SOCKET);
        assert(ep.host_or_path == "./local.sock");
        assert(ep.to_string() == "unix://./local.sock");
    }

    // 7. BIP Appendix A.0 Canonical Schemes
    {
        // stratum-local:// default port 3332
        auto ep = Endpoint::parse("stratum-local://127.0.0.1");
        assert(ep.type == EndpointType::TCP);
        assert(ep.host_or_path == "127.0.0.1");
        assert(ep.port == 3332);

        // stratum-local+tcp:// with custom port
        auto ep_tcp = Endpoint::parse("stratum-local+tcp://192.168.1.100:3334");
        assert(ep_tcp.type == EndpointType::TCP);
        assert(ep_tcp.host_or_path == "192.168.1.100");
        assert(ep_tcp.port == 3334);

        // stratum-local+tls:// default port 4332
        auto ep_tls = Endpoint::parse("stratum-local+tls://pool.example.com");
        assert(ep_tls.type == EndpointType::TCP);
        assert(ep_tls.host_or_path == "pool.example.com");
        assert(ep_tls.port == 4332);

        // stratum-local+mcast:// default port 3332
        auto ep_mcast = Endpoint::parse("stratum-local+mcast://239.255.33.32");
        assert(ep_mcast.type == EndpointType::TCP);
        assert(ep_mcast.host_or_path == "239.255.33.32");
        assert(ep_mcast.port == 3332);

        // stratum-local+ws:// default port 80 and path
        auto ep_ws = Endpoint::parse("stratum-local+ws://127.0.0.1:8080/ws");
        assert(ep_ws.type == EndpointType::TCP);
        assert(ep_ws.host_or_path == "127.0.0.1");
        assert(ep_ws.port == 8080);
        assert(ep_ws.path == "/ws");

        // stratum-local+wss:// default port 443 and path
        auto ep_wss = Endpoint::parse("stratum-local+wss://farm.internal/ws/capnp");
        assert(ep_wss.type == EndpointType::TCP);
        assert(ep_wss.host_or_path == "farm.internal");
        assert(ep_wss.port == 443);
        assert(ep_wss.path == "/ws/capnp");

        // stratum-local+unix:// filesystem socket path
        auto ep_unix = Endpoint::parse("stratum-local+unix:///run/stratum.sock");
        assert(ep_unix.type == EndpointType::UNIX_SOCKET);
        assert(ep_unix.host_or_path == "/run/stratum.sock");
        assert(ep_unix.port == 0);

        // stratum-local+unix:// abstract namespace socket
        auto ep_abs = Endpoint::parse("stratum-local+unix://@stratum-locald");
        assert(ep_abs.type == EndpointType::UNIX_SOCKET);
        assert(ep_abs.host_or_path == "@stratum-locald");
        assert(ep_abs.port == 0);

        // stratum-local:// with user identifier
        auto ep_user = Endpoint::parse("stratum-local://miner01@10.0.0.5:3332");
        assert(ep_user.type == EndpointType::TCP);
        assert(ep_user.user == "miner01");
        assert(ep_user.host_or_path == "10.0.0.5");
        assert(ep_user.port == 3332);
        assert(ep_user.to_string() == "tcp://miner01@10.0.0.5:3332");
    }

    std::cout << "  [PASS] Endpoint parsing tests passed!" << std::endl;
}

void test_endpoint_tcp_roundtrip() {
    std::cout << "[RUN] test_endpoint_tcp_roundtrip..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    auto server_ep = Endpoint::parse("127.0.0.1:29660");
    auto receiver = server_ep.listen(io_context).wait(waitScope);

    auto client_ep = Endpoint::parse("tcp://127.0.0.1:29660");
    auto client_stream = client_ep.connect(io_context).wait(waitScope);

    auto server_stream = receiver->accept().wait(waitScope);

    // Client writes to server
    const char msg[] = "ping_tcp";
    client_stream->write(msg, sizeof(msg)).wait(waitScope);

    char buf[16]{};
    server_stream->read(buf, 1, sizeof(msg)).wait(waitScope);
    assert(std::strcmp(buf, msg) == 0);

    std::cout << "  [PASS] Endpoint TCP roundtrip passed!" << std::endl;
}

void test_endpoint_unix_socket_roundtrip() {
    std::cout << "[RUN] test_endpoint_unix_socket_roundtrip..." << std::endl;

    auto io_context = kj::setupAsyncIo();
    auto& waitScope = io_context.waitScope;

    const std::string sock_path = "/tmp/test_endpoint_roundtrip.sock";
    unlink(sock_path.c_str());

    auto server_ep = Endpoint::parse("unix://" + sock_path);
    auto receiver = server_ep.listen(io_context).wait(waitScope);

    auto client_ep = Endpoint::parse(sock_path);
    auto client_stream = client_ep.connect(io_context).wait(waitScope);

    auto server_stream = receiver->accept().wait(waitScope);

    // Client writes to server over UNIX socket
    const char msg[] = "ping_unix_socket";
    client_stream->write(msg, sizeof(msg)).wait(waitScope);

    char buf[32]{};
    server_stream->read(buf, 1, sizeof(msg)).wait(waitScope);
    assert(std::strcmp(buf, msg) == 0);

    unlink(sock_path.c_str());
    std::cout << "  [PASS] Endpoint UNIX domain socket roundtrip passed!" << std::endl;
}

int main() {
    test_endpoint_parsing();
    test_endpoint_tcp_roundtrip();
    test_endpoint_unix_socket_roundtrip();
    std::cout << "\n>>> ALL ENDPOINT TESTS PASSED! <<<\n" << std::endl;
    return 0;
}
