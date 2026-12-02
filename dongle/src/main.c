/*
 * nbtmirrord: presents a USB flash drive whose video files contain a live
 * H.264 stream received from a phone over the network.
 */
#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "app.h"
#include "bot.h"
#include "ffs.h"
#include "gadget.h"
#include "h264.h"
#include "log.h"
#include "proto.h"
#include "util.h"

/*
 * Upper bound for the waits inside one READ command. Hosts give a command a
 * few seconds (4 s is documented for QNX 6.6) before they reset the device.
 */
#define READ_CMD_BUDGET_US 1500000u

static volatile sig_atomic_t g_stop;
static pthread_t g_main_thread;

typedef struct {
    ffs_t *ffs;
    bot_t *bot;
} usb_ctx_t;

/* Interrupts whatever system call the main thread is blocked in. */
static void wake_main_thread(void)
{
    if (!pthread_equal(pthread_self(), g_main_thread))
        pthread_kill(g_main_thread, SIGUSR1);
}

static void on_stop_signal(int sig)
{
    (void)sig;
    g_stop = 1;
    wake_main_thread();
    /*
     * A wake-up that lands just before the main thread blocks in endpoint
     * I/O is lost, so keep them coming until the process is gone.
     */
    static const struct itimerval every_200ms = {{0, 200000}, {0, 200000}};
    setitimer(ITIMER_REAL, &every_200ms, NULL);
}

static void on_wake_signal(int sig)
{
    if (sig == SIGALRM)
        wake_main_thread();
}

static void install_signals(void)
{
    struct sigaction sa = {0};
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_stop_signal; /* no SA_RESTART: blocking I/O must return EINTR */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = on_wake_signal;
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static void on_read_command(void *ctx)
{
    livefile_set_wait_limit(ctx, now_us() + READ_CMD_BUDGET_US);
}

static size_t usb_status(void *ctx, char *buf, size_t cap)
{
    usb_ctx_t *u = ctx;
    bot_stats_t st;
    bot_get_stats(u->bot, &st);
    int n = snprintf(buf, cap,
                     "usb=%s\ncmds=%llu\nusb_reads=%llu\nread_sectors=%llu\nfailed=%llu\n"
                     "invalid=%llu\nresets=%llu\nops=%02X %02X %02X %02X %02X %02X %02X %02X\n",
                     ffs_state_name(ffs_state(u->ffs)), (unsigned long long)st.commands,
                     (unsigned long long)st.reads, (unsigned long long)st.read_sectors,
                     (unsigned long long)st.failed, (unsigned long long)st.invalid,
                     (unsigned long long)st.resets, st.last_ops[0], st.last_ops[1], st.last_ops[2],
                     st.last_ops[3], st.last_ops[4], st.last_ops[5], st.last_ops[6],
                     st.last_ops[7]);
    return n < 0 ? 0 : NBT_MIN((size_t)n, cap - 1);
}

/* A stable serial number: hosts key their media index on it. */
static void default_serial(char *out, size_t cap)
{
    char id[64] = "";
    FILE *f = fopen("/etc/machine-id", "r");
    if (f) {
        if (!fgets(id, sizeof(id), f))
            id[0] = '\0';
        fclose(f);
    }
    id[strcspn(id, "\r\n")] = '\0';
    if (strlen(id) >= 12)
        snprintf(out, cap, "NBT%.12s", id);
    for (char *p = out; *p; p++)
        if (*p >= 'a' && *p <= 'f')
            *p = (char)(*p - 'a' + 'A');
}

static void usage(const char *prog)
{
    printf(
        "Usage: %s [options]\n"
        "\n"
        "  --port N           TCP port for the phone app (default %d)\n"
        "  --file NAME[:MB]   add a video file to the virtual disk; repeatable\n"
        "                     (default: MIRROR.h264 and MIRROR.MP4, %u MiB each)\n"
        "  --label TEXT       volume label (default MIRROR)\n"
        "  --serial TEXT      USB serial number (default: derived from machine-id)\n"
        "  --udc NAME         USB device controller (default: the first one)\n"
        "  --gadget NAME      configfs gadget name (default nbtmirror)\n"
        "\n"
        "Stream tuning (the phone app can change these at run time):\n"
        "  --max-wait-ms N    wait this long for live data before padding a read (80)\n"
        "  --idr-wait-ms N    wait this long for a fresh key frame at a new position (400)\n"
        "  --fresh-ms N       a key frame younger than this needs no new request (150)\n"
        "  --cushion-ms N     start playback this far behind live (0)\n"
        "  --max-lag-ms N     skip to the newest key frame when further behind (700)\n"
        "  --pad MODE         padding: filler or zeros (filler)\n"
        "  --hist-mb N        megabytes kept per read position for re-reads (4)\n"
        "\n"
        "Diagnostics:\n"
        "  --trace FILE       write one line per SCSI command to FILE\n"
        "  --no-standby       do not play the built-in clip while no phone is connected\n"
        "  --no-usb           run without touching USB (network side only)\n"
        "  -v, --verbose      debug logging\n"
        "  -h, --help         this text\n",
        prog, PROTO_DEFAULT_PORT, APP_DEFAULT_FILE_MB);
}

static unsigned parse_uint(const char *opt, const char *arg, unsigned lo, unsigned hi)
{
    char *end;
    unsigned long v = strtoul(arg, &end, 10);
    if (end == arg || *end != '\0' || v < lo || v > hi) {
        fprintf(stderr, "invalid value for --%s: %s (allowed %u..%u)\n", opt, arg, lo, hi);
        exit(2);
    }
    return (unsigned)v;
}

int main(int argc, char **argv)
{
    enum {
        OPT_PORT = 256, OPT_FILE, OPT_LABEL, OPT_SERIAL, OPT_UDC, OPT_GADGET, OPT_MAX_WAIT,
        OPT_IDR_WAIT, OPT_FRESH, OPT_CUSHION, OPT_MAX_LAG, OPT_PAD, OPT_HIST, OPT_TRACE,
        OPT_NO_STANDBY, OPT_NO_USB,
    };
    static const struct option opts[] = {
        {"port", required_argument, NULL, OPT_PORT},
        {"file", required_argument, NULL, OPT_FILE},
        {"label", required_argument, NULL, OPT_LABEL},
        {"serial", required_argument, NULL, OPT_SERIAL},
        {"udc", required_argument, NULL, OPT_UDC},
        {"gadget", required_argument, NULL, OPT_GADGET},
        {"max-wait-ms", required_argument, NULL, OPT_MAX_WAIT},
        {"idr-wait-ms", required_argument, NULL, OPT_IDR_WAIT},
        {"fresh-ms", required_argument, NULL, OPT_FRESH},
        {"cushion-ms", required_argument, NULL, OPT_CUSHION},
        {"max-lag-ms", required_argument, NULL, OPT_MAX_LAG},
        {"pad", required_argument, NULL, OPT_PAD},
        {"hist-mb", required_argument, NULL, OPT_HIST},
        {"trace", required_argument, NULL, OPT_TRACE},
        {"no-standby", no_argument, NULL, OPT_NO_STANDBY},
        {"no-usb", no_argument, NULL, OPT_NO_USB},
        {"verbose", no_argument, NULL, 'v'},
        {"help", no_argument, NULL, 'h'},
        {0},
    };

    app_cfg_t cfg;
    gadget_cfg_t gcfg = {.vid = 0x1d6b, .pid = 0x0104}; /* Linux Foundation composite gadget */
    const char *trace_path = NULL;
    bool use_usb = true;

    app_default_cfg(&cfg);
    default_serial(cfg.serial, sizeof(cfg.serial));
    snprintf(gcfg.name, sizeof(gcfg.name), "nbtmirror");

    int c;
    while ((c = getopt_long(argc, argv, "vh", opts, NULL)) != -1) {
        switch (c) {
        case OPT_PORT:
            cfg.port = (uint16_t)parse_uint("port", optarg, 1, 65535);
            break;
        case OPT_FILE:
            if (!app_add_file(&cfg, optarg)) {
                fprintf(stderr, "invalid --file %s (NAME or NAME:MB, 1..4095 MiB, at most %d)\n",
                        optarg, VDISK_MAX_FILES);
                return 2;
            }
            break;
        case OPT_LABEL:
            snprintf(cfg.label, sizeof(cfg.label), "%s", optarg);
            break;
        case OPT_SERIAL:
            snprintf(cfg.serial, sizeof(cfg.serial), "%s", optarg);
            break;
        case OPT_UDC:
            snprintf(gcfg.udc, sizeof(gcfg.udc), "%s", optarg);
            break;
        case OPT_GADGET:
            snprintf(gcfg.name, sizeof(gcfg.name), "%s", optarg);
            break;
        case OPT_MAX_WAIT:
            cfg.tuning.max_wait_ms = parse_uint("max-wait-ms", optarg, 5, 1000);
            break;
        case OPT_IDR_WAIT:
            cfg.tuning.idr_wait_ms = parse_uint("idr-wait-ms", optarg, 0, 2000);
            break;
        case OPT_FRESH:
            cfg.tuning.fresh_ms = parse_uint("fresh-ms", optarg, 0, 2000);
            break;
        case OPT_CUSHION:
            cfg.tuning.cushion_ms = parse_uint("cushion-ms", optarg, 0, 3000);
            break;
        case OPT_MAX_LAG:
            cfg.tuning.max_lag_ms = parse_uint("max-lag-ms", optarg, 100, 10000);
            break;
        case OPT_PAD:
            if (!strcmp(optarg, "zeros")) {
                cfg.tuning.pad_mode = H264_PAD_ZEROS;
            } else if (!strcmp(optarg, "filler")) {
                cfg.tuning.pad_mode = H264_PAD_FILLER;
            } else {
                fprintf(stderr, "invalid --pad %s (filler or zeros)\n", optarg);
                return 2;
            }
            break;
        case OPT_HIST:
            cfg.hist_mb = parse_uint("hist-mb", optarg, 1, 64);
            break;
        case OPT_TRACE:
            trace_path = optarg;
            break;
        case OPT_NO_STANDBY:
            cfg.standby = false;
            break;
        case OPT_NO_USB:
            use_usb = false;
            break;
        case 'v':
            log_set_level(LOG_DEBUG);
            break;
        case 'h':
            usage(argv[0]);
            return 0;
        default:
            usage(argv[0]);
            return 2;
        }
    }

    g_main_thread = pthread_self();
    install_signals();

    app_t app = {0};
    usb_ctx_t usb = {0};
    FILE *trace = NULL;
    bool gadget_made = false;
    int exit_code = 1;

    if (use_usb) {
        snprintf(gcfg.ffs_dir, sizeof(gcfg.ffs_dir), "/dev/ffs-%s", gcfg.name);
        snprintf(gcfg.manufacturer, sizeof(gcfg.manufacturer), "NBTMirror");
        snprintf(gcfg.product, sizeof(gcfg.product), "Screen Mirror Drive");
        snprintf(gcfg.serial, sizeof(gcfg.serial), "%s", cfg.serial);
    }

    int rc = app_start(&app, &cfg);
    if (rc < 0) {
        LOGE("startup failed: %s", strerror(-rc));
        goto out;
    }

    if (!use_usb) {
        LOGI("running without USB");
        while (!g_stop)
            pause();
        exit_code = 0;
        goto out;
    }

    if (gadget_create(&gcfg) < 0)
        goto out;
    gadget_made = true;

    usb.ffs = ffs_open(gcfg.ffs_dir);
    if (!usb.ffs)
        goto out;

    bot_transport_t tr;
    /* SCSI INQUIRY vendor is at most 8 characters; hosts show it with the product. */
    bot_identity_t id = {.vendor = "NBT", .product = "Mirror Drive", .revision = "1.00"};
    snprintf(id.serial, sizeof(id.serial), "%s", cfg.serial);
    ffs_get_transport(usb.ffs, &tr);
    usb.bot = bot_new(&tr, app.disk, &id);
    if (!usb.bot)
        goto out;
    if (trace_path) {
        trace = fopen(trace_path, "w");
        if (!trace)
            LOGW("cannot open trace file %s: %s", trace_path, strerror(errno));
        bot_set_trace(usb.bot, trace);
    }
    bot_set_read_hook(usb.bot, on_read_command, app.lf);
    app.extra_status = usb_status;
    app.extra_ctx = &usb;

    if (ffs_start(usb.ffs, g_main_thread) < 0 || gadget_bind(&gcfg) < 0)
        goto out;

    LOGI("ready: plug the dongle into the head unit");
    exit_code = 0;
    while (!g_stop) {
        if (!ffs_wait_enabled(usb.ffs, 500))
            continue;
        rc = bot_run_once(usb.bot);
        if (ffs_take_reset(usb.ffs)) {
            bot_reset(usb.bot);
            continue;
        }
        if (rc < 0 && rc != -EINTR) {
            /* Usually ESHUTDOWN: the cable was pulled or the host reset the bus. */
            LOGD("usb transfer: %s", strerror(-rc));
            usleep(20000);
        }
    }

out:
    LOGI("shutting down");
    app.extra_status = NULL;
    if (gadget_made)
        gadget_unbind(&gcfg);
    ffs_close(usb.ffs);
    if (gadget_made)
        gadget_destroy(&gcfg);
    app_stop(&app);
    bot_free(usb.bot);
    if (trace)
        fclose(trace);
    return exit_code;
}
