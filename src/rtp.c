#define _DEFAULT_SOURCE
#include "rtp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

uint16_t read_be16(const uint8_t *data)
{
    return (uint16_t)((data[0] << 8) | data[1]);
}

static uint32_t read_be32(const uint8_t *data)
{
    return ((uint32_t)read_be16(data) << 16) | read_be16(data + 2);
}

bool rtp_parse(const uint8_t *data, size_t length, struct rtp_packet *packet)
{
    if (length < 12 || data[0] >> 6 != 2)
        return false;
    size_t header = 12 + 4 * (data[0] & 15);
    if (header > length)
        return false;
    if (data[0] & 0x10) {
        if (length - header < 4)
            return false;
        header += 4 + 4 * (size_t)read_be16(data + header + 2);
        if (header > length)
            return false;
    }
    if (data[0] & 0x20) {
        const size_t padding = data[length - 1];
        if (!padding || padding > length - header)
            return false;
        length -= padding;
    }
    *packet = (struct rtp_packet){
        .sequence = read_be16(data + 2), .timestamp = read_be32(data + 4),
        .ssrc = read_be32(data + 8), .payload_type = data[1] & 127,
        .payload = data + header, .length = length - header
    };
    return true;
}

int rtp_pcm_rate(uint8_t payload_type)
{
    switch (payload_type) {
    case 11: return 44100;
    case 112: return 48000;
    case 116: return 24000;
    case 119: return 16000;
    case 122: return 12000;
    case 125: return 8000;
    default: return 0;
    }
}

int rtp_join(const char *group, uint16_t port, const char *interface)
{
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (inet_pton(AF_INET, group, &address.sin_addr) != 1 ||
        !IN_MULTICAST(ntohl(address.sin_addr.s_addr))) {
        errno = EINVAL;
        return -1;
    }
    struct ip_mreqn join = { .imr_multiaddr = address.sin_addr };
    if (interface && inet_pton(AF_INET, interface, &join.imr_address) != 1) {
        join.imr_ifindex = (int)if_nametoindex(interface);
        if (!join.imr_ifindex) {
            errno = ENODEV;
            return -1;
        }
    }
    const int socket_fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (socket_fd < 0)
        return -1;
    const int enabled = 1, disabled = 0;
    if (setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) ||
        setsockopt(socket_fd, IPPROTO_IP, IP_MULTICAST_ALL, &disabled, sizeof(disabled)) ||
        bind(socket_fd, (struct sockaddr *)&address, sizeof(address)) ||
        setsockopt(socket_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &join, sizeof(join))) {
        const int error = errno;
        close(socket_fd);
        errno = error;
        return -1;
    }
    return socket_fd;
}
