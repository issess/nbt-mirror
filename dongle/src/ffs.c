#include "ffs.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "log.h"
#include "util.h"

#define MSC_SUBCLASS_SCSI 0x06
#define MSC_PROTOCOL_BBB 0x50
#define MSC_REQ_GET_MAX_LUN 0xFE
#define MSC_REQ_RESET 0xFF

/*
 * The descriptor blobs are static initializers, so byte order conversion has
 * to be a constant expression. Every board this runs on is little endian.
 */
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "big endian hosts are not supported"
#endif
#define LE16(x) ((__le16)(x))
#define LE32(x) ((__le32)(x))

#define EP_IN_ADDR (1 | USB_DIR_IN)
#define EP_OUT_ADDR (2 | USB_DIR_OUT)

struct ffs {
    int ep0;
    int ep_in;
    int ep_out;

    pthread_t event_thread;
    bool event_thread_started;
    pthread_t io_thread;

    pthread_mutex_t lock;
    pthread_cond_t cond;
    int state;
    bool stop;
    atomic_bool reset_seen; /* for ffs_take_reset */
    atomic_uint reset_gen;  /* counts mass storage resets */
    unsigned io_gen;        /* reset_gen when the current command block arrived */
};

/* ---- descriptors --------------------------------------------------------- */

#define INTF_DESC                                                \
    {                                                            \
        .bLength = USB_DT_INTERFACE_SIZE,                        \
        .bDescriptorType = USB_DT_INTERFACE,                     \
        .bNumEndpoints = 2,                                      \
        .bInterfaceClass = USB_CLASS_MASS_STORAGE,               \
        .bInterfaceSubClass = MSC_SUBCLASS_SCSI,                 \
        .bInterfaceProtocol = MSC_PROTOCOL_BBB,                  \
        .iInterface = 1,                                         \
    }

#define EP_DESC(addr, maxpacket)                                 \
    {                                                            \
        .bLength = USB_DT_ENDPOINT_SIZE,                         \
        .bDescriptorType = USB_DT_ENDPOINT,                      \
        .bEndpointAddress = (addr),                              \
        .bmAttributes = USB_ENDPOINT_XFER_BULK,                  \
        .wMaxPacketSize = LE16(maxpacket),                    \
    }

#define SS_COMP_DESC                                             \
    {                                                            \
        .bLength = USB_DT_SS_EP_COMP_SIZE,                       \
        .bDescriptorType = USB_DT_SS_ENDPOINT_COMP,              \
    }

struct speed_descs {
    struct usb_interface_descriptor intf;
    struct usb_endpoint_descriptor_no_audio ep_in;
    struct usb_endpoint_descriptor_no_audio ep_out;
} __attribute__((packed));

struct ss_descs {
    struct usb_interface_descriptor intf;
    struct usb_endpoint_descriptor_no_audio ep_in;
    struct usb_ss_ep_comp_descriptor ep_in_comp;
    struct usb_endpoint_descriptor_no_audio ep_out;
    struct usb_ss_ep_comp_descriptor ep_out_comp;
} __attribute__((packed));

/* Endpoint files appear in descriptor order: ep1 = bulk IN, ep2 = bulk OUT. */
static const struct {
    struct usb_functionfs_descs_head_v2 header;
    __le32 fs_count;
    __le32 hs_count;
    __le32 ss_count;
    struct speed_descs fs;
    struct speed_descs hs;
    struct ss_descs ss;
} __attribute__((packed)) descriptors = {
    .header =
        {
            .magic = LE32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2),
            .length = LE32(sizeof(descriptors)),
            .flags = LE32(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC |
                             FUNCTIONFS_HAS_SS_DESC),
        },
    .fs_count = LE32(3),
    .hs_count = LE32(3),
    .ss_count = LE32(5),
    .fs = {INTF_DESC, EP_DESC(EP_IN_ADDR, 64), EP_DESC(EP_OUT_ADDR, 64)},
    .hs = {INTF_DESC, EP_DESC(EP_IN_ADDR, 512), EP_DESC(EP_OUT_ADDR, 512)},
    .ss = {INTF_DESC, EP_DESC(EP_IN_ADDR, 1024), SS_COMP_DESC, EP_DESC(EP_OUT_ADDR, 1024),
           SS_COMP_DESC},
};

#define INTERFACE_STRING "Mass Storage"

static const struct {
    struct usb_functionfs_strings_head header;
    __le16 lang;
    char str[sizeof(INTERFACE_STRING)];
} __attribute__((packed)) strings = {
    .header =
        {
            .magic = LE32(FUNCTIONFS_STRINGS_MAGIC),
            .length = LE32(sizeof(strings)),
            .str_count = LE32(1),
            .lang_count = LE32(1),
        },
    .lang = LE16(0x0409),
    .str = INTERFACE_STRING,
};

/* ---- state --------------------------------------------------------------- */

static void set_state(ffs_t *f, int state)
{
    pthread_mutex_lock(&f->lock);
    if (f->state != state) {
        LOGI("usb: %s", ffs_state_name(state));
        f->state = state;
        pthread_cond_broadcast(&f->cond);
    }
    pthread_mutex_unlock(&f->lock);
}

const char *ffs_state_name(int state)
{
    switch (state) {
    case FFS_UNBOUND:
        return "unbound";
    case FFS_BOUND:
        return "waiting";
    case FFS_ENABLED:
        return "configured";
    case FFS_SUSPENDED:
        return "suspended";
    default:
        return "?";
    }
}

int ffs_state(ffs_t *f)
{
    pthread_mutex_lock(&f->lock);
    int s = f->state;
    pthread_mutex_unlock(&f->lock);
    return s;
}

bool ffs_wait_enabled(ffs_t *f, unsigned timeout_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }

    /*
     * A suspended bus counts as usable: reading the command endpoint then
     * simply waits, and we do not depend on the controller reporting the
     * resume before the host sends its next command.
     */
    pthread_mutex_lock(&f->lock);
    while (f->state != FFS_ENABLED && f->state != FFS_SUSPENDED && !f->stop) {
        if (pthread_cond_timedwait(&f->cond, &f->lock, &ts) == ETIMEDOUT)
            break;
    }
    bool ok = (f->state == FFS_ENABLED || f->state == FFS_SUSPENDED) && !f->stop;
    pthread_mutex_unlock(&f->lock);
    return ok;
}

bool ffs_take_reset(ffs_t *f)
{
    return atomic_exchange(&f->reset_seen, false);
}

/* ---- ep0 ----------------------------------------------------------------- */

static void handle_setup(ffs_t *f, const struct usb_ctrlrequest *req)
{
    uint8_t type = req->bRequestType;
    uint16_t length = le16toh(req->wLength);

    if (type == (USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) &&
        req->bRequest == MSC_REQ_GET_MAX_LUN && length >= 1) {
        uint8_t max_lun = 0;
        if (write(f->ep0, &max_lun, 1) < 0)
            LOGW("ep0: Get Max LUN reply failed: %s", strerror(errno));
        return;
    }
    if (type == (USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE) &&
        req->bRequest == MSC_REQ_RESET) {
        LOGI("usb: mass storage reset");
        /*
         * Mark the reset before acknowledging it: the host sends nothing new
         * until the status stage below completes, so everything the I/O
         * thread still holds at this point belongs to the abandoned command.
         */
        atomic_fetch_add(&f->reset_gen, 1);
        atomic_store(&f->reset_seen, true);
        pthread_kill(f->io_thread, SIGUSR1);
        /* A zero-length read completes the status stage of a request without data. */
        if (read(f->ep0, NULL, 0) < 0)
            LOGW("ep0: reset acknowledge failed: %s", strerror(errno));
        return;
    }

    /* Anything else is not ours: I/O in the wrong direction stalls ep0. */
    LOGD("ep0: stalling request type=0x%02X req=0x%02X", type, req->bRequest);
    if (type & USB_DIR_IN) {
        if (read(f->ep0, NULL, 0) < 0 && errno != EL2HLT)
            LOGD("ep0: stall: %s", strerror(errno));
    } else {
        if (write(f->ep0, NULL, 0) < 0 && errno != EL2HLT)
            LOGD("ep0: stall: %s", strerror(errno));
    }
}

static void *event_loop(void *arg)
{
    ffs_t *f = arg;
    struct usb_functionfs_event events[4];

    for (;;) {
        ssize_t n = read(f->ep0, events, sizeof(events));
        pthread_mutex_lock(&f->lock);
        bool stop = f->stop;
        pthread_mutex_unlock(&f->lock);
        if (stop)
            break;
        if (n < 0) {
            if (errno == EINTR || errno == EIDRM)
                continue;
            LOGE("ep0: read failed: %s", strerror(errno));
            break;
        }
        for (size_t i = 0; i < (size_t)n / sizeof(events[0]); i++) {
            switch (events[i].type) {
            case FUNCTIONFS_BIND:
                set_state(f, FFS_BOUND);
                break;
            case FUNCTIONFS_UNBIND:
                set_state(f, FFS_UNBOUND);
                break;
            case FUNCTIONFS_ENABLE:
                set_state(f, FFS_ENABLED);
                break;
            case FUNCTIONFS_RESUME:
                if (ffs_state(f) == FFS_SUSPENDED)
                    set_state(f, FFS_ENABLED);
                break;
            case FUNCTIONFS_DISABLE:
                set_state(f, FFS_BOUND);
                break;
            case FUNCTIONFS_SUSPEND:
                if (ffs_state(f) == FFS_ENABLED)
                    set_state(f, FFS_SUSPENDED);
                break;
            case FUNCTIONFS_SETUP:
                handle_setup(f, &events[i].u.setup);
                break;
            default:
                break;
            }
        }
    }
    return NULL;
}

/* ---- bulk transport ------------------------------------------------------ */

static int tr_send(void *ctx, const uint8_t *buf, size_t len)
{
    ffs_t *f = ctx;
    while (len > 0) {
        /* Never queue data of a command the host has abandoned with a reset. */
        if (atomic_load(&f->reset_gen) != f->io_gen)
            return -EINTR;
        ssize_t n = write(f->ep_in, buf, len);
        if (n < 0)
            return -errno;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static int tr_recv(void *ctx, uint8_t *buf, size_t cap)
{
    ffs_t *f = ctx;
    /*
     * Sampled before the read: a reset that arrives while we wait interrupts
     * the read (EINTR), and whatever a completed read returns was sent after
     * every reset counted here.
     */
    unsigned gen = atomic_load(&f->reset_gen);
    ssize_t n = read(f->ep_out, buf, cap);
    if (n < 0)
        return -errno;
    f->io_gen = gen;
    return (int)n;
}

static void tr_stall(void *ctx)
{
    ffs_t *f = ctx;
    uint8_t dummy = 0;
    /* I/O in the wrong direction halts the endpoint (reported as EBADMSG). */
    if (read(f->ep_in, &dummy, 1) < 0 && errno != EBADMSG)
        LOGW("halting bulk-in failed: %s", strerror(errno));
    if (write(f->ep_out, &dummy, 1) < 0 && errno != EBADMSG)
        LOGW("halting bulk-out failed: %s", strerror(errno));
}

void ffs_get_transport(ffs_t *f, bot_transport_t *tr)
{
    tr->send = tr_send;
    tr->recv = tr_recv;
    tr->stall = tr_stall;
    tr->ctx = f;
}

/* ---- lifecycle ----------------------------------------------------------- */

static int open_in(const char *dir, const char *name)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        LOGE("open %s: %s", path, strerror(errno));
    return fd;
}

ffs_t *ffs_open(const char *dir)
{
    ffs_t *f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    f->ep0 = f->ep_in = f->ep_out = -1;
    pthread_mutex_init(&f->lock, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&f->cond, &attr);
    pthread_condattr_destroy(&attr);

    f->ep0 = open_in(dir, "ep0");
    if (f->ep0 < 0)
        goto fail;
    if (write(f->ep0, &descriptors, sizeof(descriptors)) < 0) {
        LOGE("writing USB descriptors: %s", strerror(errno));
        goto fail;
    }
    if (write(f->ep0, &strings, sizeof(strings)) < 0) {
        LOGE("writing USB strings: %s", strerror(errno));
        goto fail;
    }
    f->ep_in = open_in(dir, "ep1");
    f->ep_out = open_in(dir, "ep2");
    if (f->ep_in < 0 || f->ep_out < 0)
        goto fail;
    return f;

fail:
    ffs_close(f);
    return NULL;
}

int ffs_start(ffs_t *f, pthread_t io_thread)
{
    f->io_thread = io_thread;
    int rc = pthread_create(&f->event_thread, NULL, event_loop, f);
    if (rc != 0)
        return -rc;
    f->event_thread_started = true;
    return 0;
}

void ffs_stop(ffs_t *f)
{
    pthread_mutex_lock(&f->lock);
    f->stop = true;
    pthread_cond_broadcast(&f->cond);
    pthread_mutex_unlock(&f->lock);
    if (f->event_thread_started)
        pthread_kill(f->event_thread, SIGUSR1); /* interrupt the blocking ep0 read */
}

void ffs_close(ffs_t *f)
{
    if (!f)
        return;
    if (f->event_thread_started) {
        ffs_stop(f);
        /* The signal is lost if it lands just before the thread blocks; repeat it. */
        for (;;) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            if (pthread_timedjoin_np(f->event_thread, NULL, &ts) == 0)
                break;
            pthread_kill(f->event_thread, SIGUSR1);
        }
    }
    if (f->ep_in >= 0)
        close(f->ep_in);
    if (f->ep_out >= 0)
        close(f->ep_out);
    if (f->ep0 >= 0)
        close(f->ep0);
    pthread_cond_destroy(&f->cond);
    pthread_mutex_destroy(&f->lock);
    free(f);
}
