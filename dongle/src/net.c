#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "h264.h"
#include "log.h"
#include "proto.h"
#include "util.h"

#define RX_CAP (PROTO_PAYLOAD_MAX + PROTO_CLIENT_HDR)
#define CLIENT_TIMEOUT_US 5000000u /* a silent client is dropped after this */
#define TICK_MS 1000
#define LOG_QUEUE 32
#define LOG_LINE 200
#define SEND_TIMEOUT_MS 300

struct net {
    uint16_t port;
    char name[64];
    livefile_t *lf;
    net_status_fn status;
    void *status_ctx;

    pthread_t thread;
    bool started;
    atomic_bool stop;
    atomic_bool key_wanted;
    atomic_bool connected;
    int wake[2]; /* self-pipe to interrupt poll() */

    int listen_fd;
    int beacon_fd;
    int client_fd;
    bool hello_done;
    uint8_t *rx;
    size_t rx_len;
    uint64_t last_rx_us;

    pthread_mutex_t log_lock;
    char log_lines[LOG_QUEUE][LOG_LINE];
    unsigned log_head, log_count;
};

static void wake(net_t *n)
{
    char c = 0;
    if (write(n->wake[1], &c, 1) < 0) {
        /* The pipe is full, so a wake-up is already pending. */
    }
}

void net_request_key(void *net)
{
    net_t *n = net;
    if (!n)
        return;
    atomic_store(&n->key_wanted, true);
    wake(n);
}

bool net_client_connected(net_t *n)
{
    return atomic_load(&n->connected);
}

/* Log sink: queue the line for the phone. Runs with the log lock held. */
static void log_sink(int level, const char *line, void *ctx)
{
    net_t *n = ctx;
    if (level > LOG_INFO || !atomic_load(&n->connected))
        return;
    pthread_mutex_lock(&n->log_lock);
    unsigned slot = (n->log_head + n->log_count) % LOG_QUEUE;
    if (n->log_count == LOG_QUEUE)
        n->log_head = (n->log_head + 1) % LOG_QUEUE; /* drop the oldest */
    else
        n->log_count++;
    snprintf(n->log_lines[slot], LOG_LINE, "%s", line);
    pthread_mutex_unlock(&n->log_lock);
    wake(n);
}

/* ---- client connection --------------------------------------------------- */

static void drop_client(net_t *n, const char *why)
{
    if (n->client_fd < 0)
        return;
    LOGI("phone disconnected (%s)", why);
    close(n->client_fd);
    n->client_fd = -1;
    n->rx_len = 0;
    n->hello_done = false;
    atomic_store(&n->connected, false);
}

static bool send_all(net_t *n, const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len > 0) {
        ssize_t w = send(n->client_fd, p, len, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return false; /* includes the send timeout */
        }
        p += w;
        len -= (size_t)w;
    }
    return true;
}

static void send_msg(net_t *n, uint8_t type, const void *payload, size_t len)
{
    if (n->client_fd < 0 || !n->hello_done)
        return;
    uint8_t hdr[PROTO_SERVER_HDR] = {type, 0, 0, 0};
    put_le32(hdr + 4, (uint32_t)len);
    if (!send_all(n, hdr, sizeof(hdr)) || (len > 0 && !send_all(n, payload, len)))
        drop_client(n, "send failed");
}

static void send_status(net_t *n)
{
    char buf[2048];
    size_t len = n->status ? n->status(n->status_ctx, buf, sizeof(buf)) : 0;
    send_msg(n, PROTO_S_STATUS, buf, len);
}

static void flush_logs(net_t *n)
{
    for (;;) {
        char line[LOG_LINE];
        pthread_mutex_lock(&n->log_lock);
        if (n->log_count == 0) {
            pthread_mutex_unlock(&n->log_lock);
            return;
        }
        memcpy(line, n->log_lines[n->log_head], LOG_LINE);
        n->log_head = (n->log_head + 1) % LOG_QUEUE;
        n->log_count--;
        pthread_mutex_unlock(&n->log_lock);
        send_msg(n, PROTO_S_LOG, line, strlen(line));
        if (n->client_fd < 0)
            return;
    }
}

/* Applies "key=value" lines: tuning values and one-shot commands. */
static void apply_settings(net_t *n, char *text)
{
    livefile_tuning_t t;
    livefile_get_tuning(n->lf, &t);
    bool tuned = false;

    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        const char *key = line, *val = eq + 1;
        char *end;
        unsigned long num = strtoul(val, &end, 10);
        bool is_num = end != val && (*end == '\0' || *end == '\r');

        if (!strcmp(key, "max_wait_ms") && is_num) {
            t.max_wait_ms = (unsigned)NBT_MIN(NBT_MAX(num, 5ul), 1000ul);
            tuned = true;
        } else if (!strcmp(key, "idr_wait_ms") && is_num) {
            t.idr_wait_ms = (unsigned)NBT_MIN(num, 2000ul);
            tuned = true;
        } else if (!strcmp(key, "fresh_ms") && is_num) {
            t.fresh_ms = (unsigned)NBT_MIN(num, 2000ul);
            tuned = true;
        } else if (!strcmp(key, "cushion_ms") && is_num) {
            t.cushion_ms = (unsigned)NBT_MIN(num, 3000ul);
            tuned = true;
        } else if (!strcmp(key, "max_lag_ms") && is_num) {
            t.max_lag_ms = (unsigned)NBT_MIN(NBT_MAX(num, 100ul), 10000ul);
            tuned = true;
        } else if (!strcmp(key, "pad")) {
            t.pad_mode = !strncmp(val, "zeros", 5) ? H264_PAD_ZEROS : H264_PAD_FILLER;
            tuned = true;
        } else if (!strcmp(key, "drain_ms") && is_num) {
            livefile_drain(n->lf, (unsigned)num);
        } else if (!strcmp(key, "width") || !strcmp(key, "height") || !strcmp(key, "fps") ||
                   !strcmp(key, "bitrate") || !strcmp(key, "device")) {
            LOGI("phone: %s=%.60s", key, val);
        }
    }
    if (tuned) {
        livefile_set_tuning(n->lf, &t);
        LOGI("tuning: max_wait=%u idr_wait=%u fresh=%u cushion=%u max_lag=%u pad=%s",
             t.max_wait_ms, t.idr_wait_ms, t.fresh_ms, t.cushion_ms, t.max_lag_ms,
             t.pad_mode == H264_PAD_ZEROS ? "zeros" : "filler");
    }
}

/* Consumes complete messages from the receive buffer. False on a protocol error. */
static bool parse_rx(net_t *n)
{
    size_t pos = 0;

    if (!n->hello_done) {
        if (n->rx_len < 8)
            return true;
        if (memcmp(n->rx, PROTO_MAGIC, 4) != 0)
            return false;
        uint32_t len = get_le32(n->rx + 4);
        if (len > PROTO_HELLO_MAX)
            return false;
        if (n->rx_len < 8 + (size_t)len)
            return true;
        char text[PROTO_HELLO_MAX + 1];
        memcpy(text, n->rx + 8, len);
        text[len] = '\0';
        n->hello_done = true;
        atomic_store(&n->connected, true);
        apply_settings(n, text);
        send_status(n);
        pos = 8 + (size_t)len;
    }

    while (n->client_fd >= 0 && n->rx_len - pos >= PROTO_CLIENT_HDR) {
        const uint8_t *h = n->rx + pos;
        uint8_t type = h[0];
        uint32_t len = get_le32(h + 4);
        if (len > PROTO_PAYLOAD_MAX)
            return false;
        if (n->rx_len - pos < PROTO_CLIENT_HDR + (size_t)len)
            break;
        const uint8_t *payload = h + PROTO_CLIENT_HDR;

        switch (type) {
        case PROTO_C_VIDEO:
            livefile_push(n->lf, LIVE_SRC_CLIENT, payload, len);
            break;
        case PROTO_C_PING:
            break;
        case PROTO_C_CONTROL: {
            char text[PROTO_HELLO_MAX + 1];
            size_t tl = NBT_MIN((size_t)len, (size_t)PROTO_HELLO_MAX);
            memcpy(text, payload, tl);
            text[tl] = '\0';
            apply_settings(n, text);
            break;
        }
        default:
            break; /* unknown types are skipped so newer apps keep working */
        }
        pos += PROTO_CLIENT_HDR + (size_t)len;
    }

    if (pos > 0 && n->client_fd >= 0) {
        memmove(n->rx, n->rx + pos, n->rx_len - pos);
        n->rx_len -= pos;
    }
    return true;
}

static void on_client_readable(net_t *n)
{
    for (;;) {
        ssize_t r = recv(n->client_fd, n->rx + n->rx_len, RX_CAP - n->rx_len, MSG_DONTWAIT);
        if (r == 0) {
            drop_client(n, "closed by phone");
            return;
        }
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                return;
            drop_client(n, strerror(errno));
            return;
        }
        n->rx_len += (size_t)r;
        n->last_rx_us = now_us();
        if (!parse_rx(n)) {
            drop_client(n, "protocol error");
            return;
        }
        if (n->client_fd < 0)
            return;
        if (n->rx_len == RX_CAP) {
            drop_client(n, "oversized message");
            return;
        }
    }
}

static void on_accept(net_t *n)
{
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int fd = accept4(n->listen_fd, (struct sockaddr *)&addr, &alen, SOCK_CLOEXEC);
    if (fd < 0)
        return;

    /* The newest connection wins: after a Wi-Fi drop the old one is dead anyway. */
    drop_client(n, "replaced by a new connection");

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv = {.tv_sec = 0, .tv_usec = SEND_TIMEOUT_MS * 1000};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
    LOGI("phone connected from %s", ip);
    n->client_fd = fd;
    n->rx_len = 0;
    n->hello_done = false;
    n->last_rx_us = now_us();
}

/* ---- beacon -------------------------------------------------------------- */

static void send_beacon(net_t *n)
{
    if (n->beacon_fd < 0)
        return;
    char msg[160];
    int len = snprintf(msg, sizeof(msg), "%s port=%u name=%s", PROTO_BEACON_PREFIX, n->port,
                       n->name);

    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) < 0)
        return;
    for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_BROADCAST) || !i->ifa_broadaddr)
            continue;
        struct sockaddr_in dst = *(struct sockaddr_in *)i->ifa_broadaddr;
        dst.sin_port = htons(PROTO_BEACON_PORT);
        (void)sendto(n->beacon_fd, msg, (size_t)len, MSG_DONTWAIT, (struct sockaddr *)&dst,
                     sizeof(dst));
    }
    freeifaddrs(ifs);
}

/* ---- server thread ------------------------------------------------------- */

static void *net_loop(void *arg)
{
    net_t *n = arg;
    uint64_t next_tick = now_us();

    while (!atomic_load(&n->stop)) {
        struct pollfd fds[3] = {
            {.fd = n->wake[0], .events = POLLIN},
            {.fd = n->listen_fd, .events = POLLIN},
            {.fd = n->client_fd, .events = POLLIN},
        };
        uint64_t now = now_us();
        int timeout = next_tick > now ? (int)((next_tick - now) / 1000u) + 1 : 0;
        int rc = poll(fds, n->client_fd >= 0 ? 3 : 2, timeout);
        if (rc < 0 && errno != EINTR)
            break;

        if (rc > 0 && (fds[0].revents & POLLIN)) {
            char drain[64];
            while (read(n->wake[0], drain, sizeof(drain)) > 0) {
            }
        }
        if (rc > 0 && (fds[1].revents & POLLIN))
            on_accept(n);
        else if (rc > 0 && n->client_fd >= 0 && (fds[2].revents & (POLLIN | POLLHUP | POLLERR)))
            on_client_readable(n);

        if (atomic_exchange(&n->key_wanted, false))
            send_msg(n, PROTO_S_KEY_REQUEST, NULL, 0);
        flush_logs(n);

        now = now_us();
        if (now >= next_tick) {
            next_tick = now + TICK_MS * 1000u;
            send_beacon(n);
            send_status(n);
            if (n->client_fd >= 0 && now - n->last_rx_us > CLIENT_TIMEOUT_US)
                drop_client(n, "timeout");
        }
    }
    drop_client(n, "shutting down");
    return NULL;
}

/* ---- lifecycle ----------------------------------------------------------- */

net_t *net_new(uint16_t port, const char *name)
{
    net_t *n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    n->port = port;
    snprintf(n->name, sizeof(n->name), "%s", name ? name : "dongle");
    n->listen_fd = n->beacon_fd = n->client_fd = -1;
    n->wake[0] = n->wake[1] = -1;
    pthread_mutex_init(&n->log_lock, NULL);
    n->rx = malloc(RX_CAP);
    if (!n->rx || pipe2(n->wake, O_NONBLOCK | O_CLOEXEC) < 0) {
        net_free(n);
        return NULL;
    }
    return n;
}

int net_start(net_t *n, livefile_t *lf, net_status_fn status, void *ctx)
{
    n->lf = lf;
    n->status = status;
    n->status_ctx = ctx;

    n->listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (n->listen_fd < 0)
        return -errno;
    int one = 1;
    setsockopt(n->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {.sin_family = AF_INET,
                               .sin_port = htons(n->port),
                               .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(n->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(n->listen_fd, 2) < 0) {
        int err = errno;
        LOGE("cannot listen on TCP port %u: %s", n->port, strerror(err));
        return -err;
    }

    n->beacon_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (n->beacon_fd >= 0)
        setsockopt(n->beacon_fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));

    int rc = pthread_create(&n->thread, NULL, net_loop, n);
    if (rc != 0)
        return -rc;
    n->started = true;
    log_set_sink(log_sink, n);
    LOGI("listening for the phone on TCP port %u", n->port);
    return 0;
}

void net_free(net_t *n)
{
    if (!n)
        return;
    if (n->started) {
        log_set_sink(NULL, NULL);
        atomic_store(&n->stop, true);
        wake(n);
        pthread_join(n->thread, NULL);
    }
    if (n->listen_fd >= 0)
        close(n->listen_fd);
    if (n->beacon_fd >= 0)
        close(n->beacon_fd);
    if (n->wake[0] >= 0)
        close(n->wake[0]);
    if (n->wake[1] >= 0)
        close(n->wake[1]);
    pthread_mutex_destroy(&n->log_lock);
    free(n->rx);
    free(n);
}
