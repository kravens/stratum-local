#include "stratum-local/multicast.h"

#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cstring>
#include <iostream>

namespace stratum_local {

MulticastBroadcaster::MulticastBroadcaster() = default;

MulticastBroadcaster::~MulticastBroadcaster() {
    close();
}

MulticastBroadcaster::MulticastBroadcaster(MulticastBroadcaster&& other) noexcept
    : m_sockfd(other.m_sockfd),
      m_group_ip(std::move(other.m_group_ip)),
      m_port(other.m_port),
      m_dest_addr(other.m_dest_addr) {
    other.m_sockfd = -1;
}

MulticastBroadcaster& MulticastBroadcaster::operator=(MulticastBroadcaster&& other) noexcept {
    if (this != &other) {
        close();
        m_sockfd = other.m_sockfd;
        m_group_ip = std::move(other.m_group_ip);
        m_port = other.m_port;
        m_dest_addr = other.m_dest_addr;
        other.m_sockfd = -1;
    }
    return *this;
}

bool MulticastBroadcaster::init(const std::string& group_ip, uint16_t port, uint8_t ttl, bool loopback) {
    close();

    m_group_ip = group_ip;
    m_port = port;

    m_sockfd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (m_sockfd < 0) {
        std::cerr << "[MCAST] Failed to create UDP socket: " << std::strerror(errno) << std::endl;
        return false;
    }

    // Set Multicast TTL
    if (::setsockopt(m_sockfd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) < 0) {
        std::cerr << "[MCAST] Warning: Failed to set IP_MULTICAST_TTL: " << std::strerror(errno) << std::endl;
    }

    // Set Multicast Loopback
    unsigned char loop = loopback ? 1 : 0;
    if (::setsockopt(m_sockfd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)) < 0) {
        std::cerr << "[MCAST] Warning: Failed to set IP_MULTICAST_LOOP: " << std::strerror(errno) << std::endl;
    }

    // Destination address setup
    std::memset(&m_dest_addr, 0, sizeof(m_dest_addr));
    m_dest_addr.sin_family = AF_INET;
    m_dest_addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, group_ip.c_str(), &m_dest_addr.sin_addr) <= 0) {
        std::cerr << "[MCAST] Invalid multicast group IP: " << group_ip << std::endl;
        close();
        return false;
    }

    return true;
}

void MulticastBroadcaster::close() {
    if (m_sockfd >= 0) {
        ::close(m_sockfd);
        m_sockfd = -1;
    }
}

bool MulticastBroadcaster::broadcastJob(std::span<const uint8_t> unpacked_capnp_job) {
    if (m_sockfd < 0) {
        return false;
    }

    if (unpacked_capnp_job.empty()) {
        return false;
    }

    // BIP Section A.2: Message MUST fit within single unfragmented Ethernet MTU (1,500 bytes)
    if (unpacked_capnp_job.size() > MAX_MULTICAST_DATAGRAM_SIZE) {
        std::cerr << "[MCAST] Error: MiningJob datagram exceeds MTU limit ("
                  << unpacked_capnp_job.size() << " > " << MAX_MULTICAST_DATAGRAM_SIZE
                  << " bytes). Dropping unfragmented datagram." << std::endl;
        return false;
    }

    ssize_t sent = ::sendto(
        m_sockfd,
        unpacked_capnp_job.data(),
        unpacked_capnp_job.size(),
        0,
        reinterpret_cast<const struct sockaddr*>(&m_dest_addr),
        sizeof(m_dest_addr)
    );

    if (sent < 0) {
        std::cerr << "[MCAST] sendto failed: " << std::strerror(errno) << std::endl;
        return false;
    }

    return static_cast<size_t>(sent) == unpacked_capnp_job.size();
}

} // namespace stratum_local
