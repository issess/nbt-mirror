/*
 * nbd_server: exports the virtual disk as a network block device, so a
 * Linux machine can attach it and mount its FAT32 volume with the kernel's
 * own driver. This runs everything except the USB layer and stands in for
 * the head unit in tests:
 *
 *   nbd_server --nbd-port 10809 &
 *   nbd-client -N mirror 127.0.0.1 10809 /dev/nbd0 -readonly
 *   mount -o ro /dev/nbd0p1 /mnt
 *   ffplay /mnt/MIRROR.h264
 *
 * Implements the fixed newstyle handshake (NBD_OPT_EXPORT_NAME, NBD_OPT_GO,
 * NBD_OPT_INFO) and simple replies. One client at a time.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "app.h"
#include "h264.h"
#include "log.h"
#include "proto.h"
#include "util.h"

#define NBD_MAGIC 0x4e42444d41474943ull    /* "NBDMAGIC" */
#define NBD_OPTS_MAGIC 0x49484156454f5054ull /* "IHAVEOPT" */
#define NBD_REP_MAGIC 0x0003e889045565a9ull
#define NBD_REQUEST_MAGIC 0x25609513u
#define NBD_REPLY_MAGIC 0x67446698u

#define NBD_FLAG_FIXED_NEWSTYLE 1u
#define NBD_FLAG_NO_ZEROES 2u
#define NBD_FLAG_HAS_FLAGS 1u
#define NBD_FLAG_READ_ONLY 2u

enum { NBD_OPT_EXPORT_NAME = 1, NBD_OPT_ABORT = 2, NBD_OPT_INFO = 6, NBD_OPT_GO = 7 };
enum { NBD_REP_ACK = 1, NBD_REP_INFO = 3, NBD_REP_ERR_UNSUP = 0x80000001u };
enum { NBD_CMD_READ = 0, NBD_CMD_WRITE = 1, NBD_CMD_DISC = 2, NBD_CMD_FLUSH = 3 };

#define IO_CHUNK (64u * 1024u)
#define TX_FLAGS (NBD_FLAG_HAS_FLAGS | NBD_FLAG_READ_ONLY)

static volatile sig_atomic_t g_stop;
static int g_listen_fd = -1;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
    if (g_listen_fd >= 0)
        shutdown(g_listen_fd, SHUT_RDWR); /* wakes accept() */
}

static bool send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR && !g_stop)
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
            if (n < 0 && errno == EINTR && !g_stop)
                continue;
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool skip_bytes(int fd, uint32_t len)
{
    uint8_t tmp[4096];
    while (len > 0) {
        uint32_t n = NBT_MIN(len, (uint32_t)sizeof(tmp));
        if (!recv_all(fd, tmp, n))
            return false;
        len -= n;
    }
    return true;
}

static bool option_reply(int fd, uint32_t opt, uint32_t type, const void *data, uint32_t len)
{
    uint8_t hdr[20];
    put_be64(hdr, NBD_REP_MAGIC);
    put_be32(hdr + 8, opt);
    put_be32(hdr + 12, type);
    put_be32(hdr + 16, len);
    return send_all(fd, hdr, sizeof(hdr)) && (len == 0 || send_all(fd, data, len));
}

/* Returns true when the client entered the transmission phase. */
static bool handshake(int fd, uint64_t size)
{
    uint8_t hello[18], buf[32];
    put_be64(hello, NBD_MAGIC);
    put_be64(hello + 8, NBD_OPTS_MAGIC);
    put_be16(hello + 16, NBD_FLAG_FIXED_NEWSTYLE | NBD_FLAG_NO_ZEROES);
    if (!send_all(fd, hello, sizeof(hello)) || !recv_all(fd, buf, 4))
        return false;
    bool no_zeroes = get_be32(buf) & NBD_FLAG_NO_ZEROES;

    for (;;) {
        if (!recv_all(fd, buf, 16) || get_be64(buf) != NBD_OPTS_MAGIC)
            return false;
        uint32_t opt = get_be32(buf + 8);
        uint32_t len = get_be32(buf + 12);
        if (len > 65536 || !skip_bytes(fd, len)) /* any export name is ours */
            return false;

        switch (opt) {
        case NBD_OPT_EXPORT_NAME: {
            uint8_t rep[10 + 124] = {0};
            put_be64(rep, size);
            put_be16(rep + 8, TX_FLAGS);
            return send_all(fd, rep, no_zeroes ? 10 : sizeof(rep));
        }
        case NBD_OPT_INFO:
        case NBD_OPT_GO: {
            uint8_t info[12];
            put_be16(info, 0); /* NBD_INFO_EXPORT */
            put_be64(info + 2, size);
            put_be16(info + 10, TX_FLAGS);
            if (!option_reply(fd, opt, NBD_REP_INFO, info, sizeof(info)) ||
                !option_reply(fd, opt, NBD_REP_ACK, NULL, 0))
                return false;
            if (opt == NBD_OPT_GO)
                return true;
            break;
        }
        case NBD_OPT_ABORT:
            option_reply(fd, opt, NBD_REP_ACK, NULL, 0);
            return false;
        default:
            if (!option_reply(fd, opt, NBD_REP_ERR_UNSUP, NULL, 0))
                return false;
            break;
        }
    }
}

static bool simple_reply(int fd, uint32_t error, const uint8_t *cookie)
{
    uint8_t rep[16];
    put_be32(rep, NBD_REPLY_MAGIC);
    put_be32(rep + 4, error);
    memcpy(rep + 8, cookie, 8);
    return send_all(fd, rep, sizeof(rep));
}

static void serve(int fd, vdisk_t *disk, FILE *trace)
{
    uint64_t size = vdisk_sectors(disk) * VDISK_SECTOR;
    uint8_t *buf = malloc(IO_CHUNK + 2 * VDISK_SECTOR);
    uint8_t req[28];

    if (!buf || !handshake(fd, size)) {
        free(buf);
        return;
    }
    LOGI("nbd: client attached");

    while (!g_stop && recv_all(fd, req, sizeof(req))) {
        if (get_be32(req) != NBD_REQUEST_MAGIC)
            break;
        uint16_t type = get_be16(req + 6);
        const uint8_t *cookie = req + 8;
        uint64_t off = get_be64(req + 16);
        uint32_t len = get_be32(req + 24);

        if (type == NBD_CMD_DISC)
            break;
        if (type == NBD_CMD_WRITE) {
            if (!skip_bytes(fd, len) || !simple_reply(fd, EPERM, cookie))
                break;
            continue;
        }
        if (type != NBD_CMD_READ) {
            if (!simple_reply(fd, type == NBD_CMD_FLUSH ? 0 : EINVAL, cookie))
                break;
            continue;
        }
        if (off > size || len > size - off) {
            if (!simple_reply(fd, EINVAL, cookie))
                break;
            continue;
        }

        uint64_t t0 = now_us();
        if (!simple_reply(fd, 0, cookie))
            break;
        bool ok = true;
        for (uint32_t done = 0; ok && done < len;) {
            uint64_t pos = off + done;
            uint32_t n = NBT_MIN(len - done, IO_CHUNK);
            uint32_t head = (uint32_t)(pos % VDISK_SECTOR);
            uint32_t sectors = (head + n + VDISK_SECTOR - 1) / VDISK_SECTOR;
            vdisk_read(disk, pos / VDISK_SECTOR, sectors, buf);
            ok = send_all(fd, buf + head, n);
            done += n;
        }
        if (trace) {
            fprintf(trace, "%llu.%06llu READ lba=%llu n=%u ms=%llu\n",
                    (unsigned long long)(t0 / 1000000u), (unsigned long long)(t0 % 1000000u),
                    (unsigned long long)(off / VDISK_SECTOR), len / VDISK_SECTOR,
                    (unsigned long long)((now_us() - t0) / 1000u));
            fflush(trace);
        }
        if (!ok)
            break;
    }
    LOGI("nbd: client detached");
    free(buf);
}

int main(int argc, char **argv)
{
    enum { OPT_NBD_PORT = 256, OPT_PORT, OPT_FILE, OPT_NO_STANDBY, OPT_MAX_WAIT, OPT_IDR_WAIT,
           OPT_PAD, OPT_TRACE };
    static const struct option opts[] = {
        {"nbd-port", required_argument, NULL, OPT_NBD_PORT},
        {"port", required_argument, NULL, OPT_PORT},
        {"file", required_argument, NULL, OPT_FILE},
        {"no-standby", no_argument, NULL, OPT_NO_STANDBY},
        {"max-wait-ms", required_argument, NULL, OPT_MAX_WAIT},
        {"idr-wait-ms", required_argument, NULL, OPT_IDR_WAIT},
        {"pad", required_argument, NULL, OPT_PAD},
        {"trace", required_argument, NULL, OPT_TRACE},
        {"verbose", no_argument, NULL, 'v'},
        {0},
    };
    app_cfg_t cfg;
    unsigned nbd_port = 10809;
    const char *trace_path = NULL;
    int c;

    app_default_cfg(&cfg);
    while ((c = getopt_long(argc, argv, "v", opts, NULL)) != -1) {
        switch (c) {
        case OPT_NBD_PORT:
            nbd_port = (unsigned)atoi(optarg);
            break;
        case OPT_PORT:
            cfg.port = (uint16_t)atoi(optarg);
            break;
        case OPT_FILE:
            if (!app_add_file(&cfg, optarg)) {
                fprintf(stderr, "invalid --file %s\n", optarg);
                return 2;
            }
            break;
        case OPT_NO_STANDBY:
            cfg.standby = false;
            break;
        case OPT_MAX_WAIT:
            cfg.tuning.max_wait_ms = (unsigned)atoi(optarg);
            break;
        case OPT_IDR_WAIT:
            cfg.tuning.idr_wait_ms = (unsigned)atoi(optarg);
            break;
        case OPT_PAD:
            cfg.tuning.pad_mode = strcmp(optarg, "zeros") ? H264_PAD_FILLER : H264_PAD_ZEROS;
            break;
        case OPT_TRACE:
            trace_path = optarg;
            break;
        case 'v':
            log_set_level(LOG_DEBUG);
            break;
        default:
            fprintf(stderr,
                    "usage: nbd_server [--nbd-port N] [--port N] [--file NAME[:MB]]...\n"
                    "                  [--no-standby] [--max-wait-ms N] [--idr-wait-ms N]\n"
                    "                  [--pad filler|zeros] [--trace FILE] [-v]\n");
            return 2;
        }
    }

    struct sigaction sa = {0};
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    app_t app = {0};
    int rc = app_start(&app, &cfg);
    if (rc < 0) {
        LOGE("startup failed: %s", strerror(-rc));
        app_stop(&app);
        return 1;
    }
    FILE *trace = trace_path ? fopen(trace_path, "w") : NULL;

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {.sin_family = AF_INET,
                               .sin_port = htons((uint16_t)nbd_port),
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(g_listen_fd, 1) < 0) {
        LOGE("nbd: cannot listen on port %u: %s", nbd_port, strerror(errno));
        app_stop(&app);
        return 1;
    }
    LOGI("nbd: listening on 127.0.0.1:%u", nbd_port);

    while (!g_stop) {
        int fd = accept(g_listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        serve(fd, app.disk, trace);
        close(fd);
    }

    livefile_stats_t st;
    livefile_get_stats(app.lf, &st);
    LOGI("reads=%llu live=%llu pad=%llu hist=%llu new_runs=%llu resyncs=%llu overrides=%llu "
         "key_requests=%llu frames_in=%llu delay_ms=%u",
         (unsigned long long)st.reads, (unsigned long long)st.bytes_live,
         (unsigned long long)st.bytes_pad, (unsigned long long)st.bytes_hist,
         (unsigned long long)st.new_runs, (unsigned long long)st.resyncs,
         (unsigned long long)st.overrides, (unsigned long long)st.key_requests,
         (unsigned long long)st.aus_in, st.serve_delay_ms);

    close(g_listen_fd);
    if (trace)
        fclose(trace);
    app_stop(&app);
    return 0;
}
