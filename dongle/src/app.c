#include "app.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "h264.h"
#include "log.h"
#include "proto.h"
#include "util.h"

void app_default_cfg(app_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->port = PROTO_DEFAULT_PORT;
    if (gethostname(cfg->name, sizeof(cfg->name) - 1) != 0)
        snprintf(cfg->name, sizeof(cfg->name), "dongle");
    snprintf(cfg->label, sizeof(cfg->label), "MIRROR");
    snprintf(cfg->serial, sizeof(cfg->serial), "NBT000000000001");
    livefile_default_tuning(&cfg->tuning);
    cfg->hist_mb = 4;
    cfg->standby = true;
}

bool app_add_file(app_cfg_t *cfg, const char *spec)
{
    if (cfg->nfiles >= VDISK_MAX_FILES)
        return false;

    vdisk_file_t *f = &cfg->files[cfg->nfiles];
    unsigned long mb = APP_DEFAULT_FILE_MB;
    const char *colon = strrchr(spec, ':');
    size_t name_len = colon ? (size_t)(colon - spec) : strlen(spec);

    if (colon) {
        char *end;
        mb = strtoul(colon + 1, &end, 10);
        if (end == colon + 1 || *end != '\0')
            return false;
    }
    if (name_len == 0 || name_len >= sizeof(f->name) || mb < 1 || mb > 4095)
        return false;

    memcpy(f->name, spec, name_len);
    f->name[name_len] = '\0';
    f->size = (uint64_t)mb << 20; /* a multiple of the cluster size */
    cfg->nfiles++;
    return true;
}

static void read_file_cb(void *ctx, unsigned file, uint64_t off, uint8_t *out, size_t len)
{
    livefile_read(ctx, file, off, out, len);
}

static uint32_t hash_str(const char *s)
{
    uint32_t h = 2166136261u; /* FNV-1a */
    for (; *s; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static size_t status_cb(void *ctx, char *buf, size_t cap)
{
    app_t *app = ctx;
    livefile_stats_t st;
    livefile_tuning_t t;
    livefile_get_stats(app->lf, &st);
    livefile_get_tuning(app->lf, &t);

    int n = snprintf(
        buf, cap,
        "ver=1\nname=%s\nsrc=%s\nreads=%llu\nbytes_live=%llu\nbytes_pad=%llu\nbytes_hist=%llu\n"
        "new_runs=%llu\nresyncs=%llu\noverrides=%llu\nkey_requests=%llu\naus_in=%llu\n"
        "aus_dropped=%llu\ndelay_ms=%u\nfile=%s\noff=%llu\nsize=%llu\n"
        "max_wait_ms=%u\nidr_wait_ms=%u\nfresh_ms=%u\ncushion_ms=%u\nmax_lag_ms=%u\npad=%s\n",
        app->cfg.name,
        st.source == LIVE_SRC_CLIENT ? "phone" : st.source == LIVE_SRC_STANDBY ? "standby" : "none",
        (unsigned long long)st.reads, (unsigned long long)st.bytes_live,
        (unsigned long long)st.bytes_pad, (unsigned long long)st.bytes_hist,
        (unsigned long long)st.new_runs, (unsigned long long)st.resyncs,
        (unsigned long long)st.overrides, (unsigned long long)st.key_requests,
        (unsigned long long)st.aus_in, (unsigned long long)st.aus_dropped, st.serve_delay_ms,
        app->cfg.files[st.last_file].name, (unsigned long long)st.last_off,
        (unsigned long long)app->cfg.files[st.last_file].size, t.max_wait_ms, t.idr_wait_ms,
        t.fresh_ms, t.cushion_ms, t.max_lag_ms, t.pad_mode == H264_PAD_ZEROS ? "zeros" : "filler");
    size_t len = n < 0 ? 0 : NBT_MIN((size_t)n, cap - 1);
    if (app->extra_status && len < cap)
        len += app->extra_status(app->extra_ctx, buf + len, cap - len);
    return len;
}

int app_start(app_t *app, const app_cfg_t *cfg)
{
    app->cfg = *cfg;
    if (app->cfg.nfiles == 0) {
        /* The name most likely to be listed, and one the stock player is known to open. */
        app_add_file(&app->cfg, "MIRROR.h264");
        app_add_file(&app->cfg, "MIRROR.MP4");
    }

    livefile_cfg_t lcfg = {.tuning = app->cfg.tuning,
                           .hist_bytes = (size_t)app->cfg.hist_mb << 20,
                           .nfiles = app->cfg.nfiles};
    for (unsigned i = 0; i < app->cfg.nfiles; i++)
        lcfg.file_size[i] = app->cfg.files[i].size;

    app->net = net_new(app->cfg.port, app->cfg.name);
    if (!app->net)
        return -ENOMEM;
    app->lf = livefile_new(&lcfg, net_request_key, app->net);
    if (!app->lf)
        return -ENOMEM;
    app->disk = vdisk_new(app->cfg.files, app->cfg.nfiles, app->cfg.label,
                          hash_str(app->cfg.serial), read_file_cb, app->lf);
    if (!app->disk) {
        LOGE("invalid file list (names must be plain ASCII, sizes 1..4095 MiB)");
        return -EINVAL;
    }
    for (unsigned i = 0; i < app->cfg.nfiles; i++)
        LOGI("file %u: %s, %llu MiB", i, app->cfg.files[i].name,
             (unsigned long long)(app->cfg.files[i].size >> 20));
    LOGI("virtual disk: %llu MiB", (unsigned long long)(vdisk_sectors(app->disk) >> 11));

    if (app->cfg.standby) {
        app->standby = standby_start(app->lf);
        if (!app->standby)
            return -EINVAL;
    }
    return net_start(app->net, app->lf, status_cb, app);
}

void app_stop(app_t *app)
{
    if (app->lf)
        livefile_stop(app->lf);
    standby_stop(app->standby);
    net_free(app->net);
    vdisk_free(app->disk);
    livefile_free(app->lf);
    memset(app, 0, sizeof(*app));
}
