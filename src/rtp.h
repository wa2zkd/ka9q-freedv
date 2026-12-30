#ifndef KA9Q_RTP_H
#define KA9Q_RTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct rtp_packet {
    uint32_t ssrc, timestamp;
    uint16_t sequence;
    uint8_t payload_type;
    const uint8_t *payload;
    size_t length;
};

bool rtp_parse(const uint8_t *data, size_t length, struct rtp_packet *packet);
int rtp_pcm_rate(uint8_t payload_type);
int rtp_join(const char *group, uint16_t port, const char *interface);
uint16_t read_be16(const uint8_t *data);

#endif
