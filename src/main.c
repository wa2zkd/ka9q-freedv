#define _POSIX_C_SOURCE 200809L
#include "decoder.h"
#include "service.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <sndfile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE *stream)
{
    fprintf(stream,
        "Usage:\n"
        "  ka9q-freedv decode INPUT.wav OUTPUT.wav\n"
        "  ka9q-freedv serve [--channel NAME,GROUP,SSRC[,FREQUENCY_HZ]] [options]\n"
        "\n"
        "Repeat --channel for up to eight independent receivers.\n"
        "  --interface IFACE      Multicast interface name or IPv4 address\n"
        "  --rtp-port PORT        UDP port (default 5004)\n"
        "  --bind ADDRESS         Dashboard bind address (default 127.0.0.1)\n"
        "  --http-port PORT       Dashboard port (default 8088)\n"
        "  --web-dir DIRECTORY    Dashboard asset directory\n"
        "  --dial-radio NAME      Enable dial following for this radiod status name\n"
        "  --dial-group GROUP     Dedicated multicast group (default 239.255.53.18)\n"
        "  --tune-program PATH    radiod tuner (default /usr/local/bin/tune)\n");
}

static bool number(const char *value, uint64_t limit, uint64_t *parsed)
{
    if (!*value || strspn(value, "0123456789") != strlen(value))
        return false;
    errno = 0;
    *parsed = strtoull(value, NULL, 10);
    return errno == 0 && *parsed <= limit;
}

static bool parse_channel(struct channel_config *channel, const char *arg)
{
    char copy[128];
    if (strlen(arg) >= sizeof(copy))
        return false;
    strcpy(copy, arg);
    char *field[4] = {copy};
    size_t count = 1;
    for (char *next = copy; *next; next++) {
        if (*next == ',') {
            if (count == 4)
                return false;
            *next = '\0';
            field[count++] = next + 1;
        }
    }
    if (count < 3 || !*field[0] || strlen(field[0]) >= sizeof(channel->name) ||
        strlen(field[1]) >= sizeof(channel->group))
        return false;
    for (const char *next = field[0]; *next; next++)
        if (!isalnum((unsigned char)*next) && !strchr(" _.-", *next))
            return false;

    struct in_addr group;
    uint64_t ssrc;
    if (inet_pton(AF_INET, field[1], &group) != 1 || !IN_MULTICAST(ntohl(group.s_addr)) ||
        !number(field[2], UINT32_MAX, &ssrc) ||
        (count == 4 && !number(field[3], 1000000000000ull, &channel->frequency)))
        return false;
    strcpy(channel->name, field[0]);
    strcpy(channel->group, field[1]);
    channel->ssrc = (uint32_t)ssrc;
    return true;
}

static int run_service(int argc, char **argv)
{
    struct service_config config = {
        .bind_address = "127.0.0.1", .rtp_port = 5004, .http_port = 8088,
        .web_dir = DEFAULT_WEB_DIR, .dial_group = "239.255.53.18",
        .tune_program = "/usr/local/bin/tune"
    };
    static const struct option options[] = {
        {"channel", required_argument, NULL, 'c'},
        {"interface", required_argument, NULL, 'i'},
        {"rtp-port", required_argument, NULL, 'r'},
        {"bind", required_argument, NULL, 'b'},
        {"http-port", required_argument, NULL, 'p'},
        {"web-dir", required_argument, NULL, 'w'},
        {"dial-radio", required_argument, NULL, 'd'},
        {"dial-group", required_argument, NULL, 'g'},
        {"tune-program", required_argument, NULL, 't'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    int option;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        uint64_t parsed;
        switch (option) {
        case 'c': {
            struct channel_config *channel = &config.channels[config.count];
            if (config.count == MAX_CHANNELS || !parse_channel(channel, optarg))
                goto bad_options;
            for (size_t index = 0; index < config.count; index++)
                if (config.channels[index].ssrc == channel->ssrc &&
                    strcmp(config.channels[index].group, channel->group) == 0)
                    goto bad_options;
            config.count++;
            break;
        }
        case 'i':
            config.interface = optarg;
            break;
        case 'b':
            config.bind_address = optarg;
            break;
        case 'w':
            config.web_dir = optarg;
            break;
        case 'd':
            config.dial_radio = optarg;
            break;
        case 'g':
            config.dial_group = optarg;
            break;
        case 't':
            config.tune_program = optarg;
            break;
        case 'r':
        case 'p':
            if (!number(optarg, UINT16_MAX, &parsed) || !parsed)
                goto bad_options;
            if (option == 'r')
                config.rtp_port = (uint16_t)parsed;
            else
                config.http_port = (uint16_t)parsed;
            break;
        case 'h':
            usage(stdout);
            return 0;
        default:
            goto bad_options;
        }
    }
    if ((!config.count && !config.dial_radio) || optind != argc ||
        (config.dial_radio && config.count == MAX_CHANNELS))
        goto bad_options;
    if (config.dial_radio) {
        struct in_addr group;
        if (!*config.dial_radio || config.tune_program[0] != '/' ||
            inet_pton(AF_INET, config.dial_group, &group) != 1 ||
            !IN_MULTICAST(ntohl(group.s_addr)))
            goto bad_options;
        for (size_t index = 0; index < config.count; index++)
            if (!strcmp(config.channels[index].group, config.dial_group))
                goto bad_options;
        if (access(config.tune_program, X_OK)) {
            perror(config.tune_program);
            return 1;
        }
    }
    return serve(&config);

bad_options:
    usage(stderr);
    return 2;
}

static bool write_wav(void *context, const int16_t *samples, size_t count)
{
    return sf_writef_short(context, samples, (sf_count_t)count) == (sf_count_t)count;
}

static int decode_wav(const char *input_path, const char *output_path)
{
    SF_INFO input_info = {0};
    SNDFILE *input = sf_open(input_path, SFM_READ, &input_info);
    if (!input) {
        fprintf(stderr, "%s: %s\n", input_path, sf_strerror(NULL));
        return 1;
    }
    int result = 1;
    SNDFILE *output = NULL;
    struct decoder decoder = {0};
    if (input_info.channels != 1 || input_info.samplerate < RADE_MODEM_SAMPLE_RATE ||
        input_info.samplerate > 192000) {
        fprintf(stderr, "Expected mono modem audio at 8000–192000 Hz\n");
        goto cleanup;
    }
    const int fd = open(output_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) {
        perror(output_path);
        goto cleanup;
    }
    SF_INFO output_info = {
        .samplerate = RADE_SPEECH_SAMPLE_RATE, .channels = 1,
        .format = SF_FORMAT_WAV | SF_FORMAT_PCM_16
    };
    output = sf_open_fd(fd, SFM_WRITE, &output_info, SF_FALSE);
    if (!output || !decoder_open(&decoder, write_wav, output)) {
        fprintf(stderr, "Cannot initialize output or decoder\n");
    } else {
        float samples[4096];
        for (;;) {
            const sf_count_t count = sf_readf_float(input, samples, sizeof(samples) / sizeof(*samples));
            const bool end = count < (sf_count_t)(sizeof(samples) / sizeof(*samples));
            if (sf_error(input) || !decoder_feed(&decoder, input_info.samplerate,
                                                 samples, (size_t)count, end)) {
                fprintf(stderr, "Error decoding or writing WAV\n");
                break;
            }
            if (end) {
                printf("Decoded %" PRIu64 " samples at %d Hz, %" PRIu64 " end-of-over events\n",
                       decoder.speech_samples, RADE_SPEECH_SAMPLE_RATE, decoder.end_of_over);
                result = decoder.speech_samples ? 0 : 3;
                break;
            }
        }
    }
    if (output && sf_close(output))
        result = 1;
    if (close(fd))
        result = 1;
    if (result)
        unlink(output_path);

cleanup:
    decoder_close(&decoder);
    sf_close(input);
    return result;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        usage(stdout);
        return 0;
    }
    if (argc < 2 || (strcmp(argv[1], "serve") && strcmp(argv[1], "decode"))) {
        usage(stderr);
        return 2;
    }
    rade_initialize();
    if (rade_version() != 2 || rade_version_minor() < 5) {
        fprintf(stderr, "librade API 2.5 or later within major version 2 is required\n");
        rade_finalize();
        return 1;
    }
    int result = 2;
    if (strcmp(argv[1], "serve") == 0)
        result = run_service(argc - 1, argv + 1);
    else if (argc == 4)
        result = decode_wav(argv[2], argv[3]);
    else
        usage(stderr);
    rade_finalize();
    return result;
}
