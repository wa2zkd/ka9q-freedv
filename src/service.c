#define _POSIX_C_SOURCE 200809L
#include "service.h"
#include "decoder.h"
#include "rtp.h"

#include <errno.h>
#include <event2/buffer.h>
#include <event2/event.h>
#include <event2/http.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { RING_SIZE = RADE_SPEECH_SAMPLE_RATE / 2,
       IDLE_MS = 2000, MAX_PACKET_SAMPLES = 4096,
       DIAL_LEASE_MS = 6500, DIAL_RENEW_MS = 3000, TUNE_TIMEOUT_MS = 2500 };

extern char **environ;

struct channel {
    struct channel_config config;
    struct decoder decoder;
    struct event *event;
    bool *service_failed;
    int socket_fd, rate, payload_type;
    bool received;
    uint32_t next_timestamp;
    uint16_t next_sequence;
    uint64_t last_ms, packets, missing, late, invalid, resets;
    float level;
    uint64_t audio_end, audio_floor;
    uint64_t dial_used_ms, tune_started_ms;
    pid_t tuner;
    bool tune_failed;
    int16_t ring[RING_SIZE];
};

struct asset {
    const char *route, *filename, *content_type;
    uint8_t *data;
    size_t size;
};

struct service {
    size_t count;
    const struct service_config *config;
    struct event_base *base;
    struct channel channels[MAX_CHANNELS];
    struct asset assets[3];
    uint64_t last_dial_open_ms;
    bool failed;
};

static uint64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static bool save_pcm(void *context, const int16_t *samples, size_t count)
{
    struct channel *channel = context;
    for (size_t index = 0; index < count; index++)
        channel->ring[channel->audio_end++ % RING_SIZE] = samples[index];
    if (channel->audio_end - channel->audio_floor > RING_SIZE)
        channel->audio_floor = channel->audio_end - RING_SIZE;
    return true;
}

static bool accept_packet(struct channel *channel, const struct rtp_packet *packet)
{
    const int rate = rtp_pcm_rate(packet->payload_type);
    if (!rate || !packet->length || packet->length % 2 ||
        packet->length / 2 > MAX_PACKET_SAMPLES) {
        channel->invalid++;
        return true;
    }
    const uint64_t now = monotonic_ms();
    const uint32_t gap = packet->timestamp - channel->next_timestamp;
    const uint16_t sequence_gap = (uint16_t)(packet->sequence - channel->next_sequence);
    const bool continuous = channel->received && now - channel->last_ms < IDLE_MS &&
                            rate == channel->rate;
    if (continuous && (sequence_gap >= 0x8000 || gap >= 0x80000000u)) {
        channel->late++;
        return true;
    }
    const bool reset = channel->received && (!continuous || gap > (uint32_t)rate / 10);
    if (continuous)
        channel->missing += sequence_gap;
    if (reset) {
        channel->resets++;
        channel->audio_floor = channel->audio_end;
        if (!decoder_reset(&channel->decoder))
            return false;
    } else if (continuous && gap) {
        float silence[4800] = {0};
        if (!decoder_feed(&channel->decoder, rate, silence, gap, false))
            return false;
    }

    float samples[MAX_PACKET_SAMPLES];
    float energy = 0;
    const size_t count = packet->length / 2;
    for (size_t index = 0; index < count; index++) {
        const int value = read_be16(packet->payload + 2 * index);
        samples[index] = (float)(value < 32768 ? value : value - 65536) / 32768;
        energy += samples[index] * samples[index];
    }
    const float power = energy / (float)count;
    channel->level = continuous && !reset ? 0.9f * channel->level + 0.1f * power : power;
    channel->received = true;
    channel->last_ms = now;
    channel->rate = rate;
    channel->payload_type = packet->payload_type;
    channel->next_timestamp = packet->timestamp + (uint32_t)count;
    channel->next_sequence = (uint16_t)(packet->sequence + 1);
    channel->packets++;
    return decoder_feed(&channel->decoder, rate, samples, count, false);
}

static void receive_rtp(evutil_socket_t socket_fd, short flags, void *context)
{
    (void)flags;
    struct channel *channel = context;
    for (int attempt = 0; attempt < 16; attempt++) {
        uint8_t buffer[2 * MAX_PACKET_SAMPLES + 512];
        const ssize_t size = recv(socket_fd, buffer, sizeof(buffer), MSG_TRUNC);
        if (size < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                perror("RTP receive");
            return;
        }
        struct rtp_packet packet;
        if ((size_t)size > sizeof(buffer) || !rtp_parse(buffer, (size_t)size, &packet)) {
            channel->invalid++;
        } else if (packet.ssrc == channel->config.ssrc && !accept_packet(channel, &packet)) {
            fprintf(stderr, "%s: RADEV2 decoder failed\n", channel->config.name);
            *channel->service_failed = true;
            event_base_loopbreak(event_get_base(channel->event));
            return;
        }
    }
}

static void stop_tuner(struct channel *channel)
{
    if (!channel->tuner)
        return;
    kill(channel->tuner, SIGKILL);
    while (waitpid(channel->tuner, NULL, 0) < 0 && errno == EINTR)
        continue;
    channel->tuner = 0;
}

static void close_channel(struct channel *channel)
{
    stop_tuner(channel);
    if (channel->event)
        event_free(channel->event);
    if (channel->socket_fd >= 0)
        close(channel->socket_fd);
    decoder_close(&channel->decoder);
    *channel = (struct channel){.socket_fd = -1};
}

static bool open_channel(struct service *service, struct channel *channel,
                         const struct channel_config *config)
{
    channel->config = *config;
    channel->service_failed = &service->failed;
    channel->payload_type = -1;
    if (!decoder_open(&channel->decoder, save_pcm, channel)) {
        fprintf(stderr, "%s: cannot open decoder\n", channel->config.name);
        goto failure;
    }
    channel->socket_fd = rtp_join(config->group, service->config->rtp_port,
                                  service->config->interface);
    if (channel->socket_fd < 0) {
        perror(config->group);
        goto failure;
    }
    channel->event = event_new(service->base, channel->socket_fd, EV_READ | EV_PERSIST,
                               receive_rtp, channel);
    if (channel->event && !event_add(channel->event, NULL))
        return true;

failure:
    close_channel(channel);
    return false;
}

static void start_tuner(struct channel *channel, const struct service_config *config, uint64_t now)
{
    char ssrc[16], hz[20], dest[24];
    snprintf(ssrc, sizeof(ssrc), "%" PRIu32, channel->config.ssrc);
    snprintf(hz, sizeof(hz), "%" PRIu64, channel->config.frequency);
    snprintf(dest, sizeof(dest), "%s:%u", channel->config.group, config->rtp_port);
    char *const args[] = {
        (char *)config->tune_program, "--quiet", "--radio", (char *)config->dial_radio,
        "--ssrc", ssrc, "--frequency", hz, "--mode", "usb", "--channels", "1",
        "--samprate", "8000", "--encoding", "s16be", "--low", "300", "--high", "2700",
        "--destination", dest, "--lifetime", "400", NULL
    };
    char *const renew_args[] = {
        (char *)config->tune_program, "--quiet", "--radio", (char *)config->dial_radio,
        "--ssrc", ssrc, "--lifetime", "400", NULL
    };
    // Reloading the USB preset can overwrite the RTP type on a running channel.
    const bool receiving = channel->received && now - channel->last_ms < IDLE_MS;
    int error = posix_spawn(&channel->tuner, config->tune_program, NULL, NULL,
                            receiving ? renew_args : args, environ);
    channel->tune_started_ms = now;
    if (error) {
        channel->tune_failed = true;
        channel->tuner = 0;
        fprintf(stderr, "FreeDV tuner: %s\n", strerror(error));
    }
}

static void refresh_dial(evutil_socket_t fd, short flags, void *context)
{
    (void)fd;
    (void)flags;
    struct service *service = context;
    const uint64_t now = monotonic_ms();
    for (size_t index = service->count; index < MAX_CHANNELS; index++) {
        struct channel *channel = &service->channels[index];
        if (!channel->dial_used_ms)
            continue;
        if (now - channel->dial_used_ms >= DIAL_LEASE_MS) {
            close_channel(channel);
            continue;
        }
        if (channel->tuner) {
            int status;
            const pid_t result = waitpid(channel->tuner, &status, WNOHANG);
            if (result > 0 || (result < 0 && errno == ECHILD)) {
                channel->tuner = 0;
                channel->tune_failed = result < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
            } else if (now - channel->tune_started_ms >= TUNE_TIMEOUT_MS) {
                stop_tuner(channel);
                channel->tune_failed = true;
            }
        }
        if (!channel->tuner && now - channel->tune_started_ms >= DIAL_RENEW_MS)
            start_tuner(channel, service->config, now);
    }
}

static struct channel *find_dial(struct service *service, uint64_t hz, uint64_t now)
{
    for (size_t index = service->count; index < MAX_CHANNELS; index++) {
        struct channel *channel = &service->channels[index];
        if (channel->dial_used_ms && now - channel->dial_used_ms < DIAL_LEASE_MS &&
            hz == channel->config.frequency)
            return channel;
    }
    return NULL;
}

static bool unique_ssrc(const struct service *service, uint32_t *ssrc)
{
    for (int attempt = 0; attempt < 8; attempt++) {
        if (getrandom(ssrc, sizeof(*ssrc), GRND_NONBLOCK) != sizeof(*ssrc))
            return false;
        bool collision = *ssrc == 0;
        for (size_t index = 0; index < MAX_CHANNELS && !collision; index++)
            collision = service->channels[index].config.ssrc == *ssrc;
        if (!collision)
            return true;
    }
    return false;
}

static struct channel *open_dial(struct service *service, uint64_t hz, uint64_t now, int *error)
{
    struct channel *slot = NULL;
    for (size_t index = service->count; index < MAX_CHANNELS; index++) {
        struct channel *channel = &service->channels[index];
        if (!slot || channel->dial_used_ms < slot->dial_used_ms)
            slot = channel;
    }
    if (!slot || (slot->dial_used_ms && now - slot->dial_used_ms < 2000) ||
        now - service->last_dial_open_ms < 250) {
        *error = HTTP_SERVUNAVAIL;
        return NULL;
    }
    struct channel_config config = {.name = "Main Tuning", .frequency = hz};
    strcpy(config.group, service->config->dial_group);
    if (!unique_ssrc(service, &config.ssrc)) {
        *error = HTTP_INTERNAL;
        return NULL;
    }
    service->last_dial_open_ms = now;
    if (slot->dial_used_ms)
        close_channel(slot);
    if (!open_channel(service, slot, &config)) {
        *error = HTTP_INTERNAL;
        return NULL;
    }
    start_tuner(slot, service->config, now);
    return slot;
}

static void json_metric(struct evbuffer *body, float value, bool available)
{
    if (available && isfinite(value))
        evbuffer_add_printf(body, "%.2f", (double)value);
    else
        evbuffer_add(body, "null", 4);
}

static void channel_status(struct evbuffer *body, const struct channel *channels, size_t count,
                           bool dial_enabled)
{
    const uint64_t now = monotonic_ms();
    evbuffer_add_printf(body, "{\"audio_rate\":%d,\"dial_enabled\":%s,\"channels\":[",
                        RADE_SPEECH_SAMPLE_RATE, dial_enabled ? "true" : "false");
    for (size_t index = 0; index < count; index++) {
        const struct channel *channel = &channels[index];
        const struct decoder *decoder = &channel->decoder;
        const bool active = channel->received && now - channel->last_ms < IDLE_MS;
        const bool sync = active && decoder->sync;
        evbuffer_add_printf(body, "%s{\"id\":%zu,\"name\":\"%s\",\"group\":\"%s\","
            "\"ssrc\":%" PRIu32 ",\"frequency_hz\":%" PRIu64 ",\"input_rate\":%d,"
            "\"payload_type\":%d,\"active\":%s,\"sync\":%s,\"tune_failed\":%s,\"mistune\":%d,"
            "\"packets\":%" PRIu64 ",\"missing\":%" PRIu64 ",\"late\":%" PRIu64 ","
            "\"invalid\":%" PRIu64 ",\"resets\":%" PRIu64 ",\"speech_samples\":%" PRIu64 ","
            "\"end_of_over\":%" PRIu64 ",\"level_dbfs\":",
            index ? "," : "", index, channel->config.name, channel->config.group,
            channel->config.ssrc, channel->config.frequency, channel->rate,
            channel->payload_type, active ? "true" : "false", sync ? "true" : "false",
            !active && channel->tune_failed ? "true" : "false",
            active ? decoder->mistune : 0, channel->packets, channel->missing, channel->late,
            channel->invalid, channel->resets, decoder->speech_samples, decoder->end_of_over);
        json_metric(body, 10.0f * log10f(fmaxf(channel->level, 1e-12f)), active);
        evbuffer_add_printf(body, ",\"snr_db\":");
        json_metric(body, decoder->snr, sync);
        evbuffer_add_printf(body, ",\"offset_hz\":");
        json_metric(body, decoder->offset, sync);
        evbuffer_add_printf(body, ",\"clock_ppm\":");
        json_metric(body, decoder->clock_ppm, sync);
        evbuffer_add_printf(body, "}");
    }
    evbuffer_add_printf(body, "]}\n");
}

static bool decimal(const char *text, uint64_t *value)
{
    if (!text || !*text || strspn(text, "0123456789") != strlen(text))
        return false;
    errno = 0;
    *value = strtoull(text, NULL, 10);
    return errno == 0;
}

static bool audio_status(struct evhttp_request *request, struct evbuffer *body,
                         const struct channel *channel, const char *query)
{
    uint64_t start = channel->audio_end;
    if (query && (strncmp(query, "since=", 6) || !decimal(query + 6, &start)))
        return false;

    if (start > channel->audio_end)
        start = channel->audio_end;
    if (start < channel->audio_floor)
        start = channel->audio_floor;
    if (monotonic_ms() - channel->last_ms >= IDLE_MS)
        start = channel->audio_end;

    uint8_t pcm[2 * RING_SIZE];
    const size_t count = (size_t)(channel->audio_end - start);
    for (size_t index = 0; index < count; index++) {
        const uint16_t sample = (uint16_t)channel->ring[(start + index) % RING_SIZE];
        pcm[2 * index] = (uint8_t)sample;
        pcm[2 * index + 1] = (uint8_t)(sample >> 8);
    }
    char cursor[32];
    struct evkeyvalq *headers = evhttp_request_get_output_headers(request);
    snprintf(cursor, sizeof(cursor), "%" PRIu64, start);
    evhttp_add_header(headers, "X-PCM-Start", cursor);
    snprintf(cursor, sizeof(cursor), "%" PRIu64, channel->audio_end);
    evhttp_add_header(headers, "X-PCM-Next", cursor);
    evbuffer_add(body, pcm, 2 * count);
    return true;
}

static const char *dial_status(struct evhttp_request *request, struct evbuffer *body,
                               struct service *service, int *error)
{
    if (!service->config->dial_radio) {
        *error = HTTP_NOTIMPLEMENTED;
        return NULL;
    }
    const struct evkeyvalq *headers = evhttp_request_get_input_headers(request);
    const char *type = evhttp_find_header(headers, "Content-Type");
    const char *site = evhttp_find_header(headers, "Sec-Fetch-Site");
    if (!type || strcmp(type, "application/json") || (site && strcmp(site, "same-origin"))) {
        *error = HTTP_BADREQUEST;
        return NULL;
    }

    struct evbuffer *input = evhttp_request_get_input_buffer(request);
    const size_t length = evbuffer_get_length(input);
    char number[12];
    uint64_t hz;
    if (!length || length >= sizeof(number) ||
        evbuffer_copyout(input, number, length) != (ssize_t)length) {
        *error = HTTP_BADREQUEST;
        return NULL;
    }
    number[length] = '\0';
    if (strlen(number) != length || !decimal(number, &hz) || hz < 100000 || hz > 30000000) {
        *error = HTTP_BADREQUEST;
        return NULL;
    }
    const uint64_t now = monotonic_ms();
    struct channel *channel = find_dial(service, hz, now);
    if (!channel)
        channel = open_dial(service, hz, now, error);
    if (!channel)
        return NULL;
    channel->dial_used_ms = now;
    channel_status(body, channel, 1, true);
    return "application/json";
}

static void handle_http(struct evhttp_request *request, void *context)
{
    struct service *service = context;
    const struct evhttp_uri *uri = evhttp_request_get_evhttp_uri(request);
    const char *path = uri ? evhttp_uri_get_path(uri) : NULL;
    if (!path) {
        evhttp_send_error(request, HTTP_BADREQUEST, NULL);
        return;
    }
    struct evbuffer *body = evbuffer_new();
    if (!body) {
        evhttp_send_error(request, HTTP_INTERNAL, NULL);
        return;
    }
    const char *type = NULL;
    int error = HTTP_NOTFOUND;
    const enum evhttp_cmd_type method = evhttp_request_get_command(request);
    if (method == EVHTTP_REQ_POST && !strcmp(path, "/api/dial")) {
        type = dial_status(request, body, service, &error);
    } else if (method != EVHTTP_REQ_GET) {
        error = HTTP_BADMETHOD;
    } else if (strcmp(path, "/api/channels") == 0) {
        type = "application/json";
        channel_status(body, service->channels, service->count, service->config->dial_radio != NULL);
    } else if (strncmp(path, "/api/dial/audio/", 16) == 0) {
        uint64_t hz;
        struct channel *channel = decimal(path + 16, &hz) ?
            find_dial(service, hz, monotonic_ms()) : NULL;
        if (channel) {
            if (audio_status(request, body, channel, evhttp_uri_get_query(uri)))
                type = "application/octet-stream";
            else
                error = HTTP_BADREQUEST;
        }
    } else if (strncmp(path, "/api/audio/", 11) == 0) {
        uint64_t id;
        if (decimal(path + 11, &id) && id < service->count) {
            if (audio_status(request, body, &service->channels[id], evhttp_uri_get_query(uri)))
                type = "application/octet-stream";
            else
                error = HTTP_BADREQUEST;
        }
    } else {
        for (size_t index = 0; index < 3; index++) {
            const struct asset *asset = &service->assets[index];
            if (strcmp(path, asset->route) == 0) {
                type = asset->content_type;
                evbuffer_add(body, asset->data, asset->size);
                break;
            }
        }
    }
    if (type) {
        struct evkeyvalq *headers = evhttp_request_get_output_headers(request);
        evhttp_add_header(headers, "Content-Type", type);
        evhttp_add_header(headers, "Cache-Control", "no-store");
        evhttp_add_header(headers, "X-Content-Type-Options", "nosniff");
        evhttp_add_header(headers, "Content-Security-Policy",
            "default-src 'self'; object-src 'none'; base-uri 'none'; frame-ancestors 'self'");
        evhttp_send_reply(request, HTTP_OK, NULL, body);
    } else {
        evhttp_send_error(request, error, NULL);
    }
    evbuffer_free(body);
}

static bool load_asset(struct asset *asset, const char *directory)
{
    char path[4096];
    const int length = snprintf(path, sizeof(path), "%s/%s", directory, asset->filename);
    if (length < 0 || (size_t)length >= sizeof(path))
        return false;
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        return false;
    }
    enum { ASSET_LIMIT = 128 * 1024 };
    asset->data = malloc(ASSET_LIMIT + 1);
    if (asset->data)
        asset->size = fread(asset->data, 1, ASSET_LIMIT + 1, file);
    const bool ok = !ferror(file) && asset->size > 0 && asset->size <= ASSET_LIMIT;
    fclose(file);
    return ok;
}

static void stop_service(evutil_socket_t signal_number, short flags, void *context)
{
    (void)signal_number;
    (void)flags;
    event_base_loopbreak(context);
}

int serve(const struct service_config *config)
{
    struct service *service = calloc(1, sizeof(*service));
    if (!service)
        return 1;
    service->assets[0] = (struct asset){"/", "index.html", "text/html; charset=utf-8", NULL, 0};
    service->assets[1] = (struct asset){"/app.js", "app.js", "text/javascript; charset=utf-8", NULL, 0};
    service->assets[2] = (struct asset){"/style.css", "style.css", "text/css; charset=utf-8", NULL, 0};
    service->count = config->count;
    service->config = config;
    for (size_t index = 0; index < MAX_CHANNELS; index++)
        service->channels[index].socket_fd = -1;

    int result = 1;
    struct evhttp *http = NULL;
    struct event *interrupt = NULL, *terminate = NULL, *dial_timer = NULL;
    service->base = event_base_new();
    if (!service->base)
        goto cleanup;
    for (size_t index = 0; index < 3; index++)
        if (!load_asset(&service->assets[index], config->web_dir))
            goto cleanup;
    for (size_t index = 0; index < service->count; index++)
        if (!open_channel(service, &service->channels[index], &config->channels[index]))
            goto cleanup;
    if (config->dial_radio) {
        const struct timeval interval = {.tv_usec = 250000};
        dial_timer = event_new(service->base, -1, EV_PERSIST, refresh_dial, service);
        if (!dial_timer || event_add(dial_timer, &interval))
            goto cleanup;
    }

    http = evhttp_new(service->base);
    interrupt = evsignal_new(service->base, SIGINT, stop_service, service->base);
    terminate = evsignal_new(service->base, SIGTERM, stop_service, service->base);
    if (!http || !interrupt || !terminate ||
        event_add(interrupt, NULL) || event_add(terminate, NULL))
        goto cleanup;
    evhttp_set_timeout(http, 5);
    evhttp_set_max_headers_size(http, 8192);
    evhttp_set_max_body_size(http, 1024);
    evhttp_set_allowed_methods(http, EVHTTP_REQ_GET | EVHTTP_REQ_POST);
    evhttp_set_gencb(http, handle_http, service);
    if (evhttp_bind_socket(http, config->bind_address, config->http_port)) {
        fprintf(stderr, "Cannot bind HTTP on %s:%u\n", config->bind_address, config->http_port);
        goto cleanup;
    }
    fprintf(stderr, "Dashboard http://%s:%u/ with %zu channel(s)\n",
            config->bind_address, config->http_port, service->count);
    result = event_base_dispatch(service->base) == 0 && !service->failed ? 0 : 1;

cleanup:
    if (http)
        evhttp_free(http);
    if (interrupt)
        event_free(interrupt);
    if (terminate)
        event_free(terminate);
    if (dial_timer)
        event_free(dial_timer);
    for (size_t index = 0; index < MAX_CHANNELS; index++)
        close_channel(&service->channels[index]);
    if (service->base)
        event_base_free(service->base);
    for (size_t index = 0; index < 3; index++)
        free(service->assets[index].data);
    free(service);
    return result;
}
