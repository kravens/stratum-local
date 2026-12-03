#pragma once

#include <string>
#include <vector>
#include <span>
#include <cstdint>
#include <netinet/in.h>

namespace stratum_local {

/**
 * Standard unfragmented IPv4 UDP datagram payload ceiling on a 1,500-byte Ethernet MTU
 * (1,500 - 20-byte IPv4 header - 8-byte UDP header = 1,472 bytes; BIP Appendix A.1).
 */
constexpr size_t MAX_MULTICAST_DATAGRAM_SIZE = 1472;

/**
 * Default administratively scoped IPv4 multicast address (RFC 2365 / BIP Appendix A.1).
 */
constexpr const char* DEFAULT_MULTICAST_GROUP = "239.255.33.32";
constexpr uint16_t DEFAULT_MULTICAST_PORT = 3332;

/**
 * MulticastBroadcaster handles zero-delay, single-transmission job distribution
 * across local farm subnets using UDP Multicast (stratum-local+mcast://).
 */
class MulticastBroadcaster {
public:
    MulticastBroadcaster();
    ~MulticastBroadcaster();

    // Non-copyable, movable
    MulticastBroadcaster(const MulticastBroadcaster&) = delete;
    MulticastBroadcaster& operator=(const MulticastBroadcaster&) = delete;
    MulticastBroadcaster(MulticastBroadcaster&& other) noexcept;
    MulticastBroadcaster& operator=(MulticastBroadcaster&& other) noexcept;

    /**
     * Initializes the UDP multicast socket.
     *
     * @param group_ip IPv4 multicast group address (e.g., "239.255.33.32").
     * @param port Target UDP port (default 3332).
     * @param ttl Multicast Time-To-Live (default 1 for local subnet).
     * @param loopback Enable multicast loopback (allows local testing/listeners).
     * @return True if socket was created and configured successfully.
     */
    bool init(const std::string& group_ip = DEFAULT_MULTICAST_GROUP,
              uint16_t port = DEFAULT_MULTICAST_PORT,
              uint8_t ttl = 1,
              bool loopback = true);

    /**
     * Closes the multicast socket.
     */
    void close();

    /**
     * Returns true if the socket is open and ready to broadcast.
     */
    bool isEnabled() const { return m_sockfd >= 0; }

    const std::string& getGroupIp() const { return m_group_ip; }
    uint16_t getPort() const { return m_port; }

    /**
     * Broadcasts an unpacked Cap'n Proto MiningJob message envelope.
     * Note: Per BIP Section A.1, each datagram carries the same unpacked
     * single-segment Cap'n Proto stream as unicast TCP starting at Word 0.
     * UDP datagrams preserve message boundaries natively.
     *
     * @param unpacked_capnp_job Unpacked Cap'n Proto StratumMessage payload.
     * @return True if datagram was sent successfully, false on error or MTU overflow.
     */
    bool broadcastJob(std::span<const uint8_t> unpacked_capnp_job);

private:
    int m_sockfd{-1};
    std::string m_group_ip;
    uint16_t m_port{DEFAULT_MULTICAST_PORT};
    struct sockaddr_in m_dest_addr{};
};

} // namespace stratum_local
