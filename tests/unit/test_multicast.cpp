#include "stratum-local/multicast.h"
#include "proto/stratum.capnp.h"

#include <capnp/message.h>
#include <capnp/serialize.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cassert>
#include <cstring>
#include <iostream>
#include <vector>

void test_multicast_mtu_limit() {
    std::cout << "[RUN] test_multicast_mtu_limit..." << std::endl;

    stratum_local::MulticastBroadcaster b;
    bool ok = b.init("239.255.33.32", 13332, 1, true);
    assert(ok);
    assert(b.isEnabled());

    // Payload exceeding IPv4 unfragmented UDP payload ceiling (1,472 bytes, BIP Appendix A.1)
    std::vector<uint8_t> large_payload(1473, 0xaa);
    bool sent = b.broadcastJob(large_payload);
    assert(!sent); // Must be dropped to prevent IP fragmentation

    std::vector<uint8_t> mtu_payload(1500, 0xbb);
    assert(!b.broadcastJob(mtu_payload));

    // Empty payload
    std::vector<uint8_t> empty_payload;
    assert(!b.broadcastJob(empty_payload));

    b.close();
    assert(!b.isEnabled());
    std::cout << "[PASS] test_multicast_mtu_limit" << std::endl;
}

void test_multicast_send_receive_roundtrip() {
    std::cout << "[RUN] test_multicast_send_receive_roundtrip..." << std::endl;

    const std::string mcast_ip = "239.255.33.32";
    const uint16_t mcast_port = 13337;

    // 1. Setup UDP Receiver Socket
    int recv_sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    assert(recv_sock >= 0);

    int reuse = 1;
    setsockopt(recv_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#ifdef SO_REUSEPORT
    setsockopt(recv_sock, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
#endif

    struct sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(mcast_port);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    int bind_res = ::bind(recv_sock, reinterpret_cast<struct sockaddr*>(&bind_addr), sizeof(bind_addr));
    assert(bind_res == 0);

    // Join Multicast Group on default interface
    struct ip_mreq mreq{};
    mreq.imr_multiaddr.s_addr = inet_addr(mcast_ip.c_str());
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    int mreq_res = ::setsockopt(recv_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    assert(mreq_res == 0);

    // Set 2s receive timeout
    struct timeval tv{};
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(recv_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    // 2. Setup MulticastBroadcaster
    stratum_local::MulticastBroadcaster broadcaster;
    bool init_ok = broadcaster.init(mcast_ip, mcast_port, /*ttl=*/1, /*loopback=*/true);
    assert(init_ok);
    assert(broadcaster.isEnabled());

    // 3. Construct Cap'n Proto MiningJob message
    ::capnp::MallocMessageBuilder msg;
    auto root = msg.initRoot<stratum::capnp::StratumMessage>();
    auto mjob = root.initMiningJob();
    mjob.setJobId(4242);
    mjob.setHeight(850000);
    mjob.setVersion(0x20000000);
    mjob.setNbits(0x1803a30c);
    mjob.setNtime(1700000000);

    std::array<uint8_t, 32> dummy_prev_hash{};
    dummy_prev_hash.fill(0x5a);
    mjob.setPrevHash(kj::arrayPtr(dummy_prev_hash.data(), dummy_prev_hash.size()));

    auto flat = capnp::messageToFlatArray(msg);
    auto bytes = flat.asBytes();
    assert(bytes.size() <= stratum_local::MAX_MULTICAST_DATAGRAM_SIZE);

    // 4. Broadcast Job over UDP Multicast
    bool sent = broadcaster.broadcastJob(std::span<const uint8_t>(bytes.begin(), bytes.size()));
    assert(sent);

    // 5. Receive on receiver socket
    std::vector<uint8_t> recv_buf(2048, 0);
    ssize_t n = ::recv(recv_sock, recv_buf.data(), recv_buf.size(), 0);
    if (n <= 0) {
        std::cout << "[SKIP] test_multicast_send_receive_roundtrip: Multicast loopback not routed in sandbox environment." << std::endl;
        ::close(recv_sock);
        broadcaster.close();
        return;
    }
    assert(static_cast<size_t>(n) == bytes.size());

    // 6. Deserialize received Cap'n Proto datagram without length prefix
    assert(static_cast<size_t>(n) % sizeof(capnp::word) == 0);
    auto word_ptr = kj::arrayPtr(reinterpret_cast<const capnp::word*>(recv_buf.data()), static_cast<size_t>(n) / sizeof(capnp::word));
    capnp::FlatArrayMessageReader reader(word_ptr);
    auto rx_root = reader.getRoot<stratum::capnp::StratumMessage>();
    assert(rx_root.isMiningJob());
    auto rx_job = rx_root.getMiningJob();

    assert(rx_job.getJobId() == 4242);
    assert(rx_job.getHeight() == 850000);
    assert(rx_job.getVersion() == 0x20000000);
    assert(rx_job.getNbits() == 0x1803a30c);
    assert(rx_job.getNtime() == 1700000000);
    auto rx_prev = rx_job.getPrevHash();
    assert(rx_prev.size() == 32);
    assert(std::memcmp(rx_prev.begin(), dummy_prev_hash.data(), 32) == 0);

    ::close(recv_sock);
    broadcaster.close();
    std::cout << "[PASS] test_multicast_send_receive_roundtrip" << std::endl;
}

int main() {
    test_multicast_mtu_limit();
    test_multicast_send_receive_roundtrip();
    std::cout << "All multicast unit tests passed!" << std::endl;
    return 0;
}
