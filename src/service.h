#ifndef KA9Q_SERVICE_H
#define KA9Q_SERVICE_H

#include <arpa/inet.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_CHANNELS 8

struct channel_config {
    char name[48];
    char group[INET_ADDRSTRLEN];
    uint32_t ssrc;
    uint64_t frequency;
};

struct service_config {
    const char *bind_address, *interface, *web_dir;
    const char *dial_radio, *dial_group, *tune_program;
    uint16_t http_port, rtp_port;
    size_t count;
    struct channel_config channels[MAX_CHANNELS];
};

int serve(const struct service_config *config);

#endif
