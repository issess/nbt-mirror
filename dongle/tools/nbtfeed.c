/*
 * nbtfeed: plays the phone app for tests. Reads an H.264 Annex-B stream with
 * access unit delimiters from stdin and sends it to a dongle, one message per
 * access unit, as the bytes arrive.
 *
 *   ffmpeg -re -i clip.mp4 -an -c:v libx264 -profile:v baseline -bf 0 -g 30 \
 *       -tune zerolatency -x264-params aud=1:repeat-headers=1 \
 *       -flush_packets 1 -f h264 - | nbtfeed 192.168.77.1
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "h264.h"
#include "proto.h"
#include "util.h"

#define IN_CAP (8u << 20)

static bool g_verbose;

static bool send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool recv_all(int fd, void *data, size_t len)
{
    uint8_t *p = data;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool send_au(int fd, const uint8_t *au, size_t len, uint64_t pts_us)
{
    uint8_t hdr[PROTO_CLIENT_HDR] = {PROTO_C_VIDEO};
    put_le32(hdr + 4, (uint32_t)len);
    put_le64(hdr + 8, pts_us);
    return send_all(fd, hdr, sizeof(hdr)) && send_all(fd, au, len);
}

/* Prints what the dongle says. Status lines only with -v. */
static void *reader_main(void *arg)
{
    int fd = *(int *)arg;
    uint8_t hdr[PROTO_SERVER_HDR];
    char text[4096];

    while (recv_all(fd, hdr, sizeof(hdr))) {
        uint32_t len = get_le32(hdr + 4);
        if (len >= sizeof(text))
            break;
        if (!recv_all(fd, text, len))
            break;
        text[len] = '\0';
        if (hdr[0] == PROTO_S_KEY_REQUEST) {
            fprintf(stderr, "nbtfeed: dongle asks for a key frame\n");
        } else if (hdr[0] == PROTO_S_LOG) {
            fprintf(stderr, "dongle: %s\n", text);
        } else if (hdr[0] == PROTO_S_STATUS && g_verbose) {
            for (char *p = text; *p; p++)
                if (*p == '\n')
                    *p = ' ';
            fprintf(stderr, "status: %s\n", text);
        }
    }
    return NULL;
}

static int connect_to(const char *host, const char *port)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *res;
    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "nbtfeed: %s: %s\n", host, gai_strerror(rc));
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, 0);
    if (fd < 0 || connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        fprintf(stderr, "nbtfeed: connect %s:%s: %s\n", host, port, strerror(errno));
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

int main(int argc, char **argv)
{
    char hello_text[1024] = "device=nbtfeed\n";
    char port[16];
    int opt;

    snprintf(port, sizeof(port), "%d", PROTO_DEFAULT_PORT);
    while ((opt = getopt(argc, argv, "vs:p:")) != -1) {
        switch (opt) {
        case 'v':
            g_verbose = true;
            break;
        case 's': { /* a setting for the dongle, e.g. -s max_wait_ms=40 */
            size_t used = strlen(hello_text);
            snprintf(hello_text + used, sizeof(hello_text) - used, "%s\n", optarg);
            break;
        }
        case 'p':
            snprintf(port, sizeof(port), "%s", optarg);
            break;
        default:
            optind = argc;
            break;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: nbtfeed [-v] [-p PORT] [-s key=value]... HOST < stream.h264\n");
        return 2;
    }

    int fd = connect_to(argv[optind], port);
    if (fd < 0)
        return 1;

    uint8_t hello[8];
    memcpy(hello, PROTO_MAGIC, 4);
    put_le32(hello + 4, (uint32_t)strlen(hello_text));
    if (!send_all(fd, hello, sizeof(hello)) || !send_all(fd, hello_text, strlen(hello_text))) {
        fprintf(stderr, "nbtfeed: sending hello failed\n");
        return 1;
    }
    pthread_t reader;
    pthread_create(&reader, NULL, reader_main, &fd);

    uint8_t *in = malloc(IN_CAP);
    size_t have = 0;
    size_t scanned = 0; /* the bytes before this hold no further delimiter */
    uint64_t sent = 0;
    bool ok = true;

    while (ok) {
        ssize_t n = read(STDIN_FILENO, in + have, IN_CAP - have);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        have += (size_t)n;

        /* Every delimiter after the first one ends the access unit before it. */
        for (;;) {
            size_t pos = scanned;
            size_t cut = 0;
            h264_nal_t nal;
            while (h264_next_nal(in, have, &pos, &nal)) {
                if (nal.type == H264_NAL_AUD && nal.start > 0) {
                    cut = nal.start;
                    break;
                }
                /* The last unit may still be growing; look at it again next time. */
                scanned = nal.payload;
            }
            if (cut == 0)
                break;
            ok = send_au(fd, in, cut, now_us());
            sent++;
            memmove(in, in + cut, have - cut);
            have -= cut;
            scanned = H264_AUD_LEN - 2; /* just past the delimiter's start code */
            if (!ok)
                break;
        }
        if (have == IN_CAP) {
            fprintf(stderr, "nbtfeed: no access unit delimiters in the input "
                            "(encode with -x264-params aud=1)\n");
            return 1;
        }
    }
    if (ok && have > 0) {
        ok = send_au(fd, in, have, now_us());
        sent++;
    }
    fprintf(stderr, "nbtfeed: %s after %llu access units\n",
            ok ? "input ended" : "connection lost", (unsigned long long)sent);
    shutdown(fd, SHUT_RDWR);
    pthread_join(reader, NULL);
    close(fd);
    free(in);
    return ok ? 0 : 1;
}
