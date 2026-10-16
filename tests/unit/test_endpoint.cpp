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
