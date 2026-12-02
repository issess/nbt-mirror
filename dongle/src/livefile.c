#include "livefile.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "h264.h"
#include "log.h"
#include "util.h"

#define AU_SLOTS 512               /* recent access units kept for all readers */
#define AU_BUDGET (24u << 20)      /* byte budget of those units */
#define AU_MAX_LEN (4u << 20)      /* larger units are rejected */
#define MAX_RUNS 6                 /* read positions tracked per file */
#define HIST_MIN (64u << 10)       /* initial history allocation of a run */
#define PS_MAX 512                 /* largest SPS or PPS we keep */
#define KEY_REQ_GAP_US 250000u     /* minimum spacing of key frame requests */
#define RUN_STALE_US 1000000u      /* an untouched run older than this is a stale probe */
#define STORM_WINDOW_US 1000000u   /* new read positions inside this window count as a storm */
#define STORM_RUNS 3
#define SOURCE_HOLD_US 1500000u    /* standby stays quiet this long after a client frame */

/* Reference counted access unit; shared by the ring and by runs mid-unit. */
typedef struct {
    unsigned refs;
    uint32_t len;
    uint8_t data[];
} aubuf_t;

typedef struct {
    uint64_t t_us; /* arrival time */
    bool key;      /* decodable entry point: parameter sets plus IDR */
    aubuf_t *buf;
} au_slot_t;

/*
 * A run is one contiguous byte range of a file that has been given content,
 * together with the stream position that continues it. Sequential playback is
 * one long run; every probe at a new offset starts another.
 */
typedef struct {
    bool used;
    uint64_t base;  /* offset that maps to hist[0] */
    uint64_t start; /* first offset still held in hist */
    uint64_t end;   /* next offset to give content */
    uint8_t *hist;
    size_t hist_cap;

    aubuf_t *cur; /* unit being delivered, NULL at a unit boundary */
    uint32_t cur_off;
    uint64_t cur_t_us;
    uint64_t next_seq;
    bool need_key;
    bool block_for_key;       /* a read may wait past its deadline for the key frame */
    uint64_t key_deadline_us; /* after this any key frame will do */
    bool aud_done;            /* the delimiter of the next unit is already written */
    uint64_t last_use_us;
} run_t;

typedef struct {
    uint8_t sps[PS_MAX];
    uint8_t pps[PS_MAX];
    size_t sps_len;
    size_t pps_len;
} paramsets_t;

struct livefile {
    pthread_mutex_t read_lock; /* serializes host reads */
    pthread_mutex_t lock;      /* protects everything below */
    pthread_cond_t cond;

    livefile_cfg_t cfg;
    void (*request_key)(void *ctx);
    void *key_ctx;
    uint64_t last_key_req_us;

    au_slot_t ring[AU_SLOTS];
    uint64_t head_seq; /* sequence number of the next unit */
    uint64_t tail_seq; /* oldest unit still held */
    size_t ring_bytes;

    paramsets_t ps[2];
    int source;
    bool have_source;
    uint64_t last_client_us;

    run_t runs[LIVEFILE_MAX_FILES][MAX_RUNS];
    uint64_t new_run_us[STORM_RUNS];
    unsigned new_run_idx;

    uint64_t hold_until_us; /* frames are withheld until then (drain) */
    uint64_t wait_limit_us; /* no read waits past this; 0 = no limit */
    bool stop;
    livefile_stats_t stats;
    uint64_t delay_ewma_us;
};

void livefile_default_tuning(livefile_tuning_t *t)
{
    t->max_wait_ms = 80;
    t->idr_wait_ms = 400;
    t->fresh_ms = 150;
    t->cushion_ms = 0;
    t->max_lag_ms = 700;
    t->pad_mode = H264_PAD_FILLER;
}

/* ---- access unit ring ---------------------------------------------------- */

static void aubuf_unref(aubuf_t *b)
{
    if (b && --b->refs == 0)
        free(b);
}

static au_slot_t *ring_slot(livefile_t *lf, uint64_t seq)
{
    return &lf->ring[seq % AU_SLOTS];
}

static void ring_drop_tail(livefile_t *lf)
{
    au_slot_t *s = ring_slot(lf, lf->tail_seq);
    lf->ring_bytes -= s->buf->len;
    aubuf_unref(s->buf);
    s->buf = NULL;
    lf->tail_seq++;
}

static void ring_push(livefile_t *lf, aubuf_t *buf, bool key, uint64_t now)
{
    while (lf->head_seq - lf->tail_seq >= AU_SLOTS ||
           (lf->head_seq > lf->tail_seq && lf->ring_bytes + buf->len > AU_BUDGET))
        ring_drop_tail(lf);

    au_slot_t *s = ring_slot(lf, lf->head_seq);
    s->t_us = now;
    s->key = key;
    s->buf = buf;
    lf->ring_bytes += buf->len;
    lf->head_seq++;
}

/*
 * Newest key unit with sequence >= min_seq whose age is within
 * [min_age_us, max_age_us]. Returns false when there is none.
 */
static bool ring_find_key(livefile_t *lf, uint64_t min_seq, uint64_t now, uint64_t min_age_us,
                          uint64_t max_age_us, uint64_t *seq_out)
{
    uint64_t lo = NBT_MAX(min_seq, lf->tail_seq);
    for (uint64_t seq = lf->head_seq; seq > lo; seq--) {
        au_slot_t *s = ring_slot(lf, seq - 1);
        if (!s->key)
            continue;
        uint64_t age = now - s->t_us;
        if (age < min_age_us)
            continue;
        if (age > max_age_us)
            return false; /* older ones are older still */
        *seq_out = seq - 1;
        return true;
    }
    return false;
}

static void request_key_locked(livefile_t *lf, uint64_t now)
{
    if (now - lf->last_key_req_us < KEY_REQ_GAP_US && lf->last_key_req_us != 0)
        return;
    lf->last_key_req_us = now;
    lf->stats.key_requests++;
    if (lf->request_key)
        lf->request_key(lf->key_ctx);
}

/* ---- source side --------------------------------------------------------- */

static void store_paramset(uint8_t *dst, size_t *dst_len, const uint8_t *nal, size_t len)
{
    if (len + 4 > PS_MAX)
        return;
    dst[0] = 0;
    dst[1] = 0;
    dst[2] = 0;
    dst[3] = 1;
    memcpy(dst + 4, nal, len);
    *dst_len = len + 4;
}

// @MX:ANCHOR: [AUTO] Single entry point for every stream source (network client, standby clip, tests).
// @MX:REASON: Guarantees the ring invariant that playback can start at any key unit: each key unit
//             carries its own delimiter and parameter sets, and a source change only happens on one.
void livefile_push(livefile_t *lf, int source, const uint8_t *au, size_t len)
{
    if (source != LIVE_SRC_STANDBY && source != LIVE_SRC_CLIENT)
        return;
    if (len == 0 || len > AU_MAX_LEN)
        return;

    bool has_idr = false, has_sps = false, has_pps = false, has_vcl = false;
    size_t body = 0; /* offset after a leading delimiter, which we replace */
    size_t pos = 0;
    h264_nal_t nal;
    const uint8_t *sps = NULL, *pps = NULL;
    size_t sps_len = 0, pps_len = 0;
    bool first = true;

    while (h264_next_nal(au, len, &pos, &nal)) {
        switch (nal.type) {
        case H264_NAL_AUD:
            if (first)
                body = pos;
            break;
        case H264_NAL_SPS:
            has_sps = true;
            sps = au + nal.payload;
            sps_len = nal.end - nal.payload;
            break;
        case H264_NAL_PPS:
            has_pps = true;
            pps = au + nal.payload;
            pps_len = nal.end - nal.payload;
            break;
        case H264_NAL_IDR:
            has_idr = true;
            has_vcl = true;
            break;
        case H264_NAL_SLICE:
        case 2:
        case 3:
        case 4:
            has_vcl = true;
            break;
        default:
            break;
        }
        first = false;
    }

    uint64_t now = now_us();
    pthread_mutex_lock(&lf->lock);

    paramsets_t *ps = &lf->ps[source];
    if (sps)
        store_paramset(ps->sps, &ps->sps_len, sps, sps_len);
    if (pps)
        store_paramset(ps->pps, &ps->pps_len, pps, pps_len);

    if (source == LIVE_SRC_CLIENT) {
        lf->last_client_us = now;
    } else if (lf->last_client_us != 0 && now - lf->last_client_us < SOURCE_HOLD_US) {
        pthread_mutex_unlock(&lf->lock);
        return; /* the client is alive; standby stays out of the way */
    }

    if (!has_vcl) {
        pthread_mutex_unlock(&lf->lock);
        return; /* parameter sets only; remembered above */
    }

    bool key = has_idr && ps->sps_len > 0 && ps->pps_len > 0;
    if (!lf->have_source || lf->source != source) {
        if (!key) {
            /* A new source may only take over at a decodable entry point. */
            lf->stats.aus_dropped++;
            if (source == LIVE_SRC_CLIENT)
                request_key_locked(lf, now);
            pthread_mutex_unlock(&lf->lock);
            return;
        }
        if (lf->have_source)
            LOGI("stream source: %s", source == LIVE_SRC_CLIENT ? "phone" : "standby");
        lf->source = source;
        lf->have_source = true;
    }

    size_t extra = H264_AUD_LEN;
    bool add_ps = key && !(has_sps && has_pps);
    if (add_ps)
        extra += ps->sps_len + ps->pps_len;

    aubuf_t *buf = malloc(sizeof(*buf) + extra + (len - body));
    if (!buf) {
        lf->stats.aus_dropped++;
        pthread_mutex_unlock(&lf->lock);
        return;
    }
    uint8_t *p = buf->data;
    memcpy(p, h264_aud, H264_AUD_LEN);
    p += H264_AUD_LEN;
    if (add_ps) {
        memcpy(p, ps->sps, ps->sps_len);
        p += ps->sps_len;
        memcpy(p, ps->pps, ps->pps_len);
        p += ps->pps_len;
    }
    memcpy(p, au + body, len - body);
    buf->len = (uint32_t)(extra + (len - body));
    buf->refs = 1;

    ring_push(lf, buf, key, now);
    lf->stats.aus_in++;
    pthread_cond_broadcast(&lf->cond);
    pthread_mutex_unlock(&lf->lock);
}

bool livefile_client_idle(livefile_t *lf, unsigned idle_ms)
{
    uint64_t now = now_us();
    pthread_mutex_lock(&lf->lock);
    bool idle = lf->last_client_us == 0 || now - lf->last_client_us >= (uint64_t)idle_ms * 1000u;
    pthread_mutex_unlock(&lf->lock);
    return idle;
}

/* ---- runs ---------------------------------------------------------------- */

static void run_release(run_t *r)
{
    aubuf_unref(r->cur);
    free(r->hist);
    memset(r, 0, sizeof(*r));
}

static run_t *run_containing(livefile_t *lf, unsigned f, uint64_t pos)
{
    for (unsigned i = 0; i < MAX_RUNS; i++) {
        run_t *r = &lf->runs[f][i];
        if (r->used && pos >= r->start && pos < r->end)
            return r;
    }
    return NULL;
}

static run_t *run_ending_at(livefile_t *lf, unsigned f, uint64_t pos)
{
    for (unsigned i = 0; i < MAX_RUNS; i++) {
        run_t *r = &lf->runs[f][i];
        if (r->used && r->end == pos)
            return r;
    }
    return NULL;
}

/* Offset where the nearest other run above pos starts, or the file size. */
static uint64_t run_junction(livefile_t *lf, unsigned f, uint64_t pos)
{
    uint64_t j = lf->cfg.file_size[f];
    for (unsigned i = 0; i < MAX_RUNS; i++) {
        run_t *r = &lf->runs[f][i];
        if (r->used && r->start > pos && r->start < j)
            j = r->start;
    }
    return j;
}

static run_t *run_new(livefile_t *lf, unsigned f, uint64_t pos, uint64_t now)
{
    run_t *victim = NULL;
    for (unsigned i = 0; i < MAX_RUNS; i++) {
        run_t *r = &lf->runs[f][i];
        if (!r->used) {
            victim = r;
            break;
        }
        if (!victim || r->last_use_us < victim->last_use_us)
            victim = r;
    }
    if (victim->used)
        run_release(victim);

    /* Several new positions in quick succession are a host probing the file. */
    bool storm = true;
    for (unsigned i = 0; i < STORM_RUNS; i++) {
        if (lf->new_run_us[i] == 0 || now - lf->new_run_us[i] > STORM_WINDOW_US)
            storm = false;
    }
    lf->new_run_us[lf->new_run_idx] = now;
    lf->new_run_idx = (lf->new_run_idx + 1) % STORM_RUNS;

    const livefile_tuning_t *t = &lf->cfg.tuning;
    victim->used = true;
    victim->base = victim->start = victim->end = pos;
    victim->need_key = true;
    victim->block_for_key = !storm;
    victim->key_deadline_us =
        storm ? now : now + (uint64_t)(t->idr_wait_ms + t->cushion_ms) * 1000u;
    victim->last_use_us = now;
    lf->stats.new_runs++;
    LOGD("file %u: new read position at %llu%s", f, (unsigned long long)pos,
         storm ? " (probe storm)" : "");
    return victim;
}

/* Appends n bytes at r->end, growing or sliding the history window. */
static void run_append(livefile_t *lf, run_t *r, const uint8_t *src, size_t n)
{
    size_t max_cap = lf->cfg.hist_bytes;
    uint64_t held = r->end - r->start;

    if (held + n > r->hist_cap && r->hist_cap < max_cap) {
        size_t cap = r->hist_cap ? r->hist_cap : HIST_MIN;
        while (cap < held + n && cap < max_cap)
            cap *= 2;
        cap = NBT_MIN(cap, max_cap);
        uint8_t *nb = malloc(cap);
        if (nb) {
            /* Re-lay the held bytes so that offset `start` maps to index 0. */
            for (uint64_t i = 0; i < held; i++)
                nb[i] = r->hist[(r->start + i - r->base) % r->hist_cap];
            free(r->hist);
            r->hist = nb;
            r->hist_cap = cap;
            r->base = r->start;
        }
    }
    if (r->hist_cap == 0) {
        /* Out of memory: keep the run without history. */
        r->end += n;
        r->start = r->base = r->end;
        return;
    }

    if (n >= r->hist_cap) {
        src += n - r->hist_cap;
        r->end += n - r->hist_cap;
        n = r->hist_cap;
    }
    size_t idx = (size_t)((r->end - r->base) % r->hist_cap);
    size_t first = NBT_MIN(n, r->hist_cap - idx);
    memcpy(r->hist + idx, src, first);
    memcpy(r->hist, src + first, n - first);
    r->end += n;
    if (r->end - r->start > r->hist_cap)
        r->start = r->end - r->hist_cap;
}

static void run_copy(const run_t *r, uint64_t off, uint8_t *dst, size_t n)
{
    size_t idx = (size_t)((off - r->base) % r->hist_cap);
    size_t first = NBT_MIN(n, r->hist_cap - idx);
    memcpy(dst, r->hist + idx, first);
    memcpy(dst + first, r->hist, n - first);
}

/*
 * Chooses the unit a run delivers next. Called at a unit boundary. Returns
 * NULL when the run has to wait for the stream.
 */
static au_slot_t *run_pick(livefile_t *lf, run_t *r, uint64_t now)
{
    const livefile_tuning_t *t = &lf->cfg.tuning;
    uint64_t cushion_us = (uint64_t)t->cushion_ms * 1000u;
    uint64_t fresh_us = cushion_us + (uint64_t)t->fresh_ms * 1000u;

    uint64_t key_wait_us = (uint64_t)(t->idr_wait_ms + t->cushion_ms) * 1000u;

    if (now < lf->hold_until_us) {
        /* Draining: withhold frames so the player's buffer empties, then restart fresh. */
        r->need_key = true;
        r->block_for_key = false;
        r->key_deadline_us = lf->hold_until_us + key_wait_us;
        return NULL;
    }

    if (lf->head_seq == lf->tail_seq)
        return NULL;

    if (!r->need_key && r->next_seq < lf->tail_seq) {
        /*
         * The host paused long enough for our position to fall out of the
         * ring. Restart at a fresh key frame: starting at an old one would
         * hand the player a burst that it then plays late forever.
         */
        r->need_key = true;
        r->block_for_key = true;
        r->key_deadline_us = now + key_wait_us;
    }

    if (r->need_key) {
        uint64_t seq;
        bool expired = now >= r->key_deadline_us;
        bool found = ring_find_key(lf, r->next_seq, now, cushion_us, fresh_us, &seq);
        if (!found && expired) {
            found = ring_find_key(lf, r->next_seq, now, cushion_us, UINT64_MAX, &seq) ||
                    ring_find_key(lf, r->next_seq, now, 0, UINT64_MAX, &seq);
            /* Settling for an old key frame; make sure the next reader finds a newer one. */
            request_key_locked(lf, now);
        }
        if (found) {
            r->next_seq = seq;
            r->need_key = false;
            r->block_for_key = false;
            return ring_slot(lf, seq);
        }
        request_key_locked(lf, now);
        return NULL;
    }

    if (r->next_seq >= lf->head_seq)
        return NULL;

    au_slot_t *s = ring_slot(lf, r->next_seq);
    au_slot_t *newest = ring_slot(lf, lf->head_seq - 1);
    uint64_t lag = newest->t_us - s->t_us;
    if (lag > cushion_us + (uint64_t)t->max_lag_ms * 1000u) {
        /* Too far behind live: skip ahead at a key frame, never mid-stream. */
        uint64_t seq;
        if (ring_find_key(lf, r->next_seq + 1, now, cushion_us, fresh_us, &seq)) {
            r->next_seq = seq;
            lf->stats.resyncs++;
            return ring_slot(lf, seq);
        }
        request_key_locked(lf, now);
    }
    return s;
}

/*
 * Gives up to n bytes of stream to out for run r, whose next offset is pos.
 * No unit is started that would cross `junction`. Waits until `deadline` for
 * more data. Returns the bytes written; the rest is the caller's to pad.
 */
static size_t run_fill(livefile_t *lf, run_t *r, uint8_t *out, size_t n, uint64_t pos,
                       uint64_t junction, uint64_t deadline)
{
    size_t done = 0;

    while (done < n && !lf->stop) {
        if (!r->cur) {
            uint64_t now = now_us();
            au_slot_t *s = run_pick(lf, r, now);
            if (!s) {
                uint64_t limit = deadline;
                if (r->need_key && r->block_for_key && r->key_deadline_us > limit)
                    limit = r->key_deadline_us;
                if (lf->wait_limit_us && limit > lf->wait_limit_us)
                    limit = lf->wait_limit_us;
                if (now >= limit)
                    break;
                struct timespec ts; /* the condition variable uses CLOCK_MONOTONIC */
                ts.tv_sec = (time_t)(limit / 1000000u);
                ts.tv_nsec = (long)(limit % 1000000u) * 1000;
                pthread_cond_timedwait(&lf->cond, &lf->lock, &ts);
                continue;
            }
            uint32_t skip = r->aud_done ? H264_AUD_LEN : 0;
            if (pos + done + (s->buf->len - skip) > junction)
                break; /* would straddle another run or the end of the file */
            r->cur = s->buf;
            r->cur->refs++;
            r->cur_off = skip;
            r->cur_t_us = s->t_us;
            r->next_seq++;
            r->aud_done = false;
        }

        size_t c = NBT_MIN(n - done, (size_t)(r->cur->len - r->cur_off));
        memcpy(out + done, r->cur->data + r->cur_off, c);
        done += c;
        r->cur_off += (uint32_t)c;
        if (r->cur_off == r->cur->len) {
            uint64_t delay = now_us() - r->cur_t_us;
            lf->delay_ewma_us = lf->delay_ewma_us ? (lf->delay_ewma_us * 7 + delay) / 8 : delay;
            aubuf_unref(r->cur);
            r->cur = NULL;
        }
    }
    return done;
}

/*
 * Pads n bytes at a unit boundary. The first padding after a unit ends with
 * the delimiter of the next unit, which tells the decoder the picture is
 * complete without waiting for more data. `closing` is false when the bytes
 * right after the padding belong to another run, which brings its own.
 */
static void run_pad(livefile_t *lf, run_t *r, uint8_t *out, size_t n, bool closing)
{
    int mode = lf->cfg.tuning.pad_mode;
    if (closing && !r->aud_done && !r->need_key && n >= H264_AUD_LEN) {
        h264_write_padding(out, n - H264_AUD_LEN, mode);
        memcpy(out + n - H264_AUD_LEN, h264_aud, H264_AUD_LEN);
        r->aud_done = true;
    } else {
        h264_write_padding(out, n, mode);
    }
}

// @MX:ANCHOR: [AUTO] The only path by which file content reaches the USB host.
// @MX:REASON: Callers (SCSI READ via vdisk, NBD test server, unit tests) rely on three invariants:
//             a range returns the same bytes when read again, padding only sits between complete
//             units, and the call returns within max_wait_ms (idr_wait_ms at a new position).
void livefile_read(livefile_t *lf, unsigned file, uint64_t off, uint8_t *out, size_t len)
{
    pthread_mutex_lock(&lf->read_lock);
    pthread_mutex_lock(&lf->lock);

    if (file >= lf->cfg.nfiles || off >= lf->cfg.file_size[file] || lf->stop) {
        memset(out, 0, len);
        pthread_mutex_unlock(&lf->lock);
        pthread_mutex_unlock(&lf->read_lock);
        return;
    }
    uint64_t size = lf->cfg.file_size[file];
    if (off + len > size) {
        memset(out + (size - off), 0, len - (size_t)(size - off));
        len = (size_t)(size - off);
    }

    uint64_t now = now_us();
    uint64_t deadline = now + (uint64_t)lf->cfg.tuning.max_wait_ms * 1000u;
    uint64_t pos = off;
    size_t rem = len;

    lf->stats.reads++;
    lf->stats.last_file = file;
    lf->stats.last_off = off;

    while (rem > 0) {
        run_t *r = run_containing(lf, file, pos);
        if (r) {
            run_t *flow = (pos == r->start) ? run_ending_at(lf, file, pos) : NULL;
            if (flow && now - flow->last_use_us < RUN_STALE_US &&
                now - r->last_use_us > RUN_STALE_US) {
                /*
                 * Sequential playback arrived at a range an old probe touched.
                 * The host is asking for it, so it does not have it cached:
                 * let the live stream run through instead of replaying the probe.
                 */
                run_release(r);
                lf->stats.overrides++;
                continue;
            }
            size_t n = (size_t)NBT_MIN((uint64_t)rem, r->end - pos);
            run_copy(r, pos, out, n);
            r->last_use_us = now;
            lf->stats.bytes_hist += n;
            out += n;
            pos += n;
            rem -= n;
            continue;
        }

        r = run_ending_at(lf, file, pos);
        if (!r)
            r = run_new(lf, file, pos, now);

        uint64_t junction = run_junction(lf, file, pos);
        size_t n = (size_t)NBT_MIN((uint64_t)rem, junction - pos);
        size_t got = run_fill(lf, r, out, n, pos, junction, deadline);
        if (got < n)
            run_pad(lf, r, out + got, n - got, pos + n < junction || junction == size);
        run_append(lf, r, out, n);
        now = now_us();
        r->last_use_us = now;
        lf->stats.bytes_live += got;
        lf->stats.bytes_pad += n - got;
        out += n;
        pos += n;
        rem -= n;
    }

    pthread_mutex_unlock(&lf->lock);
    pthread_mutex_unlock(&lf->read_lock);
}

/* ---- lifecycle and control ----------------------------------------------- */

livefile_t *livefile_new(const livefile_cfg_t *cfg, void (*request_key)(void *ctx), void *ctx)
{
    if (cfg->nfiles == 0 || cfg->nfiles > LIVEFILE_MAX_FILES)
        return NULL;

    livefile_t *lf = calloc(1, sizeof(*lf));
    if (!lf)
        return NULL;
    lf->cfg = *cfg;
    if (lf->cfg.hist_bytes < HIST_MIN)
        lf->cfg.hist_bytes = HIST_MIN;
    lf->request_key = request_key;
    lf->key_ctx = ctx;
    pthread_mutex_init(&lf->read_lock, NULL);
    pthread_mutex_init(&lf->lock, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&lf->cond, &attr);
    pthread_condattr_destroy(&attr);
    return lf;
}

void livefile_free(livefile_t *lf)
{
    if (!lf)
        return;
    for (unsigned f = 0; f < LIVEFILE_MAX_FILES; f++)
        for (unsigned i = 0; i < MAX_RUNS; i++)
            if (lf->runs[f][i].used)
                run_release(&lf->runs[f][i]);
    while (lf->head_seq > lf->tail_seq)
        ring_drop_tail(lf);
    pthread_cond_destroy(&lf->cond);
    pthread_mutex_destroy(&lf->lock);
    pthread_mutex_destroy(&lf->read_lock);
    free(lf);
}

void livefile_set_tuning(livefile_t *lf, const livefile_tuning_t *t)
{
    pthread_mutex_lock(&lf->lock);
    lf->cfg.tuning = *t;
    pthread_mutex_unlock(&lf->lock);
}

void livefile_get_tuning(livefile_t *lf, livefile_tuning_t *t)
{
    pthread_mutex_lock(&lf->lock);
    *t = lf->cfg.tuning;
    pthread_mutex_unlock(&lf->lock);
}

void livefile_get_stats(livefile_t *lf, livefile_stats_t *st)
{
    pthread_mutex_lock(&lf->lock);
    *st = lf->stats;
    st->serve_delay_ms = (unsigned)(lf->delay_ewma_us / 1000u);
    st->source = lf->have_source ? lf->source : -1;
    pthread_mutex_unlock(&lf->lock);
}

void livefile_drain(livefile_t *lf, unsigned ms)
{
    pthread_mutex_lock(&lf->lock);
    lf->hold_until_us = now_us() + (uint64_t)NBT_MIN(ms, 5000u) * 1000u;
    pthread_mutex_unlock(&lf->lock);
    LOGI("drain: withholding frames for %u ms", NBT_MIN(ms, 5000u));
}

void livefile_set_wait_limit(livefile_t *lf, uint64_t abs_us)
{
    pthread_mutex_lock(&lf->lock);
    lf->wait_limit_us = abs_us;
    pthread_mutex_unlock(&lf->lock);
}

void livefile_stop(livefile_t *lf)
{
    pthread_mutex_lock(&lf->lock);
    lf->stop = true;
    pthread_cond_broadcast(&lf->cond);
    pthread_mutex_unlock(&lf->lock);
}
