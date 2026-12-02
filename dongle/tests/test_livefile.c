/*
 * Live file engine tests. A feeder thread plays the phone (or the standby
 * clip) with synthetic access units whose payload is self-describing, the
 * test plays the USB host, and a scanner checks that whatever the host read
 * is a well-formed stream: every unit complete and uncorrupted, padding only
 * between units, and every discontinuity landing on a key frame.
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "h264.h"
#include "livefile.h"
#include "log.h"
#include "test_util.h"
#include "util.h"

#define KIB 1024u
#define MIB (1024u * 1024u)
#define CHUNK (16 * KIB)
#define FRAME_MAX (16 * KIB)
#define HDR_TEXT 15 /* source letter, 8 hex digits of sequence, 6 of body length */

/* ---- synthetic stream ---------------------------------------------------- */

/* Printable, so a payload can never imitate a start code. */
static uint8_t body_byte(int src, uint32_t seq, size_t i)
{
    return (uint8_t)(0x21 + ((seq * 31u + (uint32_t)i * 7u + (uint32_t)src * 13u) % 90u));
}

static size_t make_param_sets(uint8_t *out, int src)
{
    static const uint8_t tmpl[18] = {0, 0, 0, 1, 0x67, 'S', 'P', 'S', '?',
                                     0, 0, 0, 1, 0x68, 'P', 'P', 'S', '?'};
    memcpy(out, tmpl, sizeof(tmpl));
    out[8] = out[17] = (uint8_t)('A' + src);
    return sizeof(tmpl);
}

static size_t make_frame(uint8_t *out, int src, uint32_t seq, bool key, bool aud, bool inline_ps,
                         size_t body_len)
{
    size_t n = 0;
    char text[HDR_TEXT + 1];

    if (aud) {
        memcpy(out, h264_aud, H264_AUD_LEN);
        n += H264_AUD_LEN;
    }
    if (key && inline_ps)
        n += make_param_sets(out + n, src);
    out[n++] = 0;
    out[n++] = 0;
    out[n++] = 0;
    out[n++] = 1;
    out[n++] = key ? 0x65 : 0x41;
    snprintf(text, sizeof(text), "%c%08X%06zX", 'A' + src, seq, body_len);
    memcpy(out + n, text, HDR_TEXT);
    n += HDR_TEXT;
    for (size_t i = 0; i < body_len; i++)
        out[n++] = body_byte(src, seq, i);
    return n;
}

typedef struct {
    livefile_t *lf;
    int src;
    unsigned interval_us;
    unsigned key_every;   /* 0: key frames only when asked */
    bool inline_ps;       /* key frames carry their parameter sets */
    bool aud;             /* frames start with a delimiter */
    bool honor_requests;
    bool no_initial_key;  /* the first frame is not a key frame */
    atomic_bool stop;
    atomic_bool key_wanted;
    atomic_uint next_seq;
    pthread_t thread;
} feeder_t;

static atomic_uint g_key_requests;
static feeder_t *g_key_target;

static void on_key_request(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&g_key_requests, 1);
    if (g_key_target)
        atomic_store(&g_key_target->key_wanted, true);
}

static void *feeder_main(void *arg)
{
    feeder_t *f = arg;
    uint8_t *buf = malloc(FRAME_MAX);
    uint32_t seq = 0;

    if (!f->inline_ps)
        livefile_push(f->lf, f->src, buf, make_param_sets(buf, f->src));

    while (!atomic_load(&f->stop)) {
        bool wanted = atomic_exchange(&f->key_wanted, false) && f->honor_requests;
        bool key = wanted || (seq == 0 && !f->no_initial_key) ||
                   (f->key_every && seq > 0 && seq % f->key_every == 0);
        size_t body = key ? 6000 : 300 + (seq * 37u) % 2500u;
        size_t n = make_frame(buf, f->src, seq, key, f->aud, f->inline_ps, body);
        livefile_push(f->lf, f->src, buf, n);
        atomic_store(&f->next_seq, ++seq);
        usleep(f->interval_us);
    }
    free(buf);
    return NULL;
}

static void feeder_start(feeder_t *f, livefile_t *lf, int src, unsigned interval_us,
                         unsigned key_every)
{
    memset(f, 0, sizeof(*f));
    f->lf = lf;
    f->src = src;
    f->interval_us = interval_us;
    f->key_every = key_every;
    f->inline_ps = true;
    f->aud = true;
    f->honor_requests = true;
}

static void feeder_run(feeder_t *f)
{
    if (f->src == LIVE_SRC_CLIENT)
        g_key_target = f;
    pthread_create(&f->thread, NULL, feeder_main, f);
}

static void feeder_stop(feeder_t *f)
{
    atomic_store(&f->stop, true);
    pthread_join(f->thread, NULL);
    if (g_key_target == f)
        g_key_target = NULL;
}

/* ---- stream scanner ------------------------------------------------------ */

typedef struct {
    unsigned frames, keys, fillers;
    unsigned jumps;       /* forward discontinuities (always at a key frame) */
    unsigned backward;    /* key frames older than their predecessor */
    unsigned src_changes;
    unsigned errors;
    bool first_key;
    uint32_t first_seq, last_seq;
    int first_src, last_src;
    const char *first_error;
} scan_t;

static void scan_fail(scan_t *sc, const char *what)
{
    if (!sc->errors)
        sc->first_error = what;
    sc->errors++;
}

/*
 * Checks buf as a stream. With partial_tail the last unit may be cut off by
 * the end of the buffer (the host simply has not read further yet).
 */
static void scan_stream(const uint8_t *buf, size_t len, bool partial_tail, scan_t *sc)
{
    size_t pos = 0;
    h264_nal_t nal, peek;
    bool has_aud = false, has_sps = false, has_pps = false;
    int ps_src = -1;

    memset(sc, 0, sizeof(*sc));
    sc->first_src = sc->last_src = -1;

    while (h264_next_nal(buf, len, &pos, &nal)) {
        size_t look = pos;
        bool last = !h264_next_nal(buf, len, &look, &peek);
        if (last && partial_tail)
            break;

        const uint8_t *p = buf + nal.payload;
        size_t plen = nal.end - nal.payload;

        switch (nal.type) {
        case H264_NAL_AUD:
            if (plen != 2 || p[1] != 0xF0)
                scan_fail(sc, "malformed delimiter");
            if (has_aud)
                scan_fail(sc, "two delimiters without a picture between them");
            has_aud = true;
            has_sps = has_pps = false;
            break;
        case H264_NAL_SPS:
        case H264_NAL_PPS:
            if (plen != 5 || memcmp(p + 1, nal.type == H264_NAL_SPS ? "SPS" : "PPS", 3) != 0) {
                scan_fail(sc, "corrupt parameter set");
                break;
            }
            if (nal.type == H264_NAL_SPS)
                has_sps = true;
            else
                has_pps = true;
            ps_src = p[4] - 'A';
            break;
        case H264_NAL_FILLER:
            if (p[plen - 1] != 0x80)
                scan_fail(sc, "filler without stop bit");
            for (size_t i = 1; i + 1 < plen; i++) {
                if (p[i] != 0xFF) {
                    scan_fail(sc, "corrupt filler");
                    break;
                }
            }
            sc->fillers++;
            break;
        case H264_NAL_IDR:
        case H264_NAL_SLICE: {
            char text[HDR_TEXT + 1];
            unsigned seq;
            size_t body;
            bool key = nal.type == H264_NAL_IDR;

            if (plen < 1 + HDR_TEXT) {
                scan_fail(sc, "truncated frame header");
                break;
            }
            memcpy(text, p + 1, HDR_TEXT);
            text[HDR_TEXT] = '\0';
            int src = text[0] - 'A';
            if (src < 0 || src > 1 || sscanf(text + 1, "%8X%6zX", &seq, &body) != 2) {
                scan_fail(sc, "corrupt frame header");
                break;
            }
            if (plen != 1 + HDR_TEXT + body) {
                scan_fail(sc, "frame cut short or padded inside");
                break;
            }
            for (size_t i = 0; i < body; i++) {
                if (p[1 + HDR_TEXT + i] != body_byte(src, seq, i)) {
                    scan_fail(sc, "corrupt frame body");
                    break;
                }
            }
            if (!has_aud)
                scan_fail(sc, "frame without delimiter");
            if (key && !(has_sps && has_pps && ps_src == src))
                scan_fail(sc, "key frame without its parameter sets");

            if (sc->frames == 0) {
                sc->first_key = key;
                sc->first_seq = seq;
                sc->first_src = src;
            } else if (src != sc->last_src) {
                sc->src_changes++;
                if (!key)
                    scan_fail(sc, "source changed on a non-key frame");
            } else if (seq != sc->last_seq + 1) {
                if (!key)
                    scan_fail(sc, "discontinuity on a non-key frame");
                else if (seq > sc->last_seq)
                    sc->jumps++;
                else
                    sc->backward++;
            }
            sc->frames++;
            sc->keys += key;
            sc->last_seq = seq;
            sc->last_src = src;
            has_aud = false;
            break;
        }
        default:
            scan_fail(sc, "unexpected unit type");
            break;
        }
    }
}

#define CHECK_SCAN_OK(sc)                                                     \
    do {                                                                      \
        CHECK_EQ((sc).errors, 0);                                             \
        if ((sc).errors)                                                      \
            fprintf(stderr, "    first error: %s\n", (sc).first_error);       \
    } while (0)

/* ---- helpers ------------------------------------------------------------- */

static livefile_t *new_lf(unsigned max_wait, unsigned idr_wait, unsigned fresh, unsigned max_lag)
{
    livefile_cfg_t cfg = {0};
    livefile_default_tuning(&cfg.tuning);
    cfg.tuning.max_wait_ms = max_wait;
    cfg.tuning.idr_wait_ms = idr_wait;
    cfg.tuning.fresh_ms = fresh;
    cfg.tuning.max_lag_ms = max_lag;
    cfg.hist_bytes = 4 * MIB;
    cfg.nfiles = 2;
    cfg.file_size[0] = 64ull * MIB;
    cfg.file_size[1] = 1ull * MIB;
    atomic_store(&g_key_requests, 0);
    return livefile_new(&cfg, on_key_request, NULL);
}

/* Reads [off, off + total) like a host: chunk by chunk, in order. */
static void read_seq(livefile_t *lf, unsigned file, uint64_t off, uint8_t *out, size_t total)
{
    for (size_t done = 0; done < total; done += CHUNK)
        livefile_read(lf, file, off + done, out + done, NBT_MIN((size_t)CHUNK, total - done));
}

static unsigned elapsed_ms(uint64_t since_us)
{
    return (unsigned)((now_us() - since_us) / 1000u);
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

/* ---- tests --------------------------------------------------------------- */

static void test_no_stream_is_padding(void)
{
    livefile_t *lf = new_lf(20, 60, 50, 700);
    uint8_t buf[4096];
    scan_t sc;

    uint64_t t0 = now_us();
    livefile_read(lf, 0, 0, buf, sizeof(buf));
    unsigned first = elapsed_ms(t0);
    CHECK(first >= 50 && first < 400); /* a new position waits for a key frame */
    scan_stream(buf, sizeof(buf), false, &sc);
    CHECK_SCAN_OK(sc);
    CHECK_EQ(sc.frames, 0);
    CHECK(sc.fillers > 0);
    CHECK_EQ(atomic_load(&g_key_requests), 0); /* nobody to ask while nothing has arrived */

    t0 = now_us();
    livefile_read(lf, 0, sizeof(buf), buf, sizeof(buf));
    CHECK(elapsed_ms(t0) < 200); /* after that only the ordinary wait applies */

    livefile_tuning_t t;
    livefile_get_tuning(lf, &t);
    t.pad_mode = H264_PAD_ZEROS;
    livefile_set_tuning(lf, &t);
    livefile_read(lf, 0, 2 * sizeof(buf), buf, sizeof(buf));
    CHECK(all_zero(buf, sizeof(buf)));
    livefile_free(lf);
}

static void test_sequential_playback(void)
{
    livefile_t *lf = new_lf(20, 100, 50, 700);
    feeder_t f;
    feeder_start(&f, lf, LIVE_SRC_CLIENT, 4000, 25);
    feeder_run(&f);
    usleep(30000);

    size_t total = 512 * KIB;
    uint8_t *buf = malloc(total), *again = malloc(total);
    read_seq(lf, 0, 0, buf, total);
    unsigned live_seq = atomic_load(&f.next_seq);

    scan_t sc;
    scan_stream(buf, total, true, &sc);
    CHECK_SCAN_OK(sc);
    CHECK(sc.first_key);
    CHECK(sc.frames > 50);
    CHECK_EQ(sc.backward, 0);
    CHECK(memcmp(buf, h264_aud, H264_AUD_LEN) == 0); /* the file starts with a delimiter */
    CHECK(live_seq - sc.last_seq < 60);              /* the host is served what just arrived */

    /* Whatever was served once is served again, in any slicing. */
    livefile_stats_t before, after;
    livefile_get_stats(lf, &before);
    livefile_read(lf, 0, 0, again, total);
    CHECK(memcmp(buf, again, total) == 0);
    livefile_read(lf, 0, 12345, again, 5000);
    CHECK(memcmp(buf + 12345, again, 5000) == 0);
    livefile_read(lf, 0, total - 777, again, 777);
    CHECK(memcmp(buf + total - 777, again, 777) == 0);
    livefile_get_stats(lf, &after);
    CHECK_EQ(after.bytes_hist - before.bytes_hist, total + 5000 + 777);
    CHECK_EQ(after.new_runs, 1);
    CHECK_EQ(after.bytes_live + after.bytes_pad, total);
    CHECK(after.bytes_live > 0 && after.bytes_pad > 0);

    feeder_stop(&f);
    livefile_free(lf);
    free(buf);
    free(again);
}

/* MediaCodec style input: parameter sets once up front, frames without delimiters. */
static void test_bare_frames_get_headers(void)
{
    livefile_t *lf = new_lf(20, 100, 50, 700);
    feeder_t f;
    feeder_start(&f, lf, LIVE_SRC_CLIENT, 4000, 10);
    f.inline_ps = false;
    f.aud = false;
    feeder_run(&f);
    usleep(30000);

    size_t total = 256 * KIB;
    uint8_t *buf = malloc(total);
    read_seq(lf, 0, 0, buf, total);
    scan_t sc;
    scan_stream(buf, total, true, &sc);
    CHECK_SCAN_OK(sc);
    CHECK(sc.first_key);
    CHECK(sc.keys >= 3);

    feeder_stop(&f);
    livefile_free(lf);
    free(buf);
}

/* A read at a new offset must begin with a key frame that is fresh, not a stored one. */
static void test_new_position_gets_fresh_key(void)
{
    livefile_t *lf = new_lf(20, 300, 50, 700);
    feeder_t f;
    feeder_start(&f, lf, LIVE_SRC_CLIENT, 4000, 0); /* key frames only on request */
    feeder_run(&f);
    usleep(200000);

    uint8_t *buf = malloc(2 * CHUNK);
    for (unsigned i = 0; i < 2; i++) {
        unsigned before = atomic_load(&f.next_seq);
        uint64_t t0 = now_us();
        read_seq(lf, 0, (uint64_t)(8 + i * 8) * MIB, buf, 2 * CHUNK);
        scan_t sc;
        scan_stream(buf, 2 * CHUNK, true, &sc);
        CHECK_SCAN_OK(sc);
        CHECK(sc.first_key);
        CHECK(memcmp(buf, h264_aud, H264_AUD_LEN) == 0);
        CHECK(sc.first_seq >= before); /* produced in answer to our request */
        CHECK(sc.first_seq < before + 40);
        CHECK(elapsed_ms(t0) < 300);
        usleep(300000); /* let the key frame age and the request limiter reset */
    }
    CHECK(atomic_load(&g_key_requests) >= 2);

    feeder_stop(&f);
    livefile_free(lf);
    free(buf);
}

/* A source that ignores key frame requests still gets played, from its last key frame. */
static void test_settles_for_old_key(void)
{
    livefile_t *lf = new_lf(20, 60, 20, 5000);
    feeder_t f;
    feeder_start(&f, lf, LIVE_SRC_CLIENT, 4000, 100);
    f.honor_requests = false;
    feeder_run(&f);
    usleep(150000);

    uint8_t *buf = malloc(4 * CHUNK);
    uint64_t t0 = now_us();
    read_seq(lf, 0, 0, buf, 4 * CHUNK);
    scan_t sc;
    scan_stream(buf, 4 * CHUNK, true, &sc);
    CHECK_SCAN_OK(sc);
    CHECK(sc.first_key);
    CHECK(sc.first_seq % 100 == 0);
    CHECK(elapsed_ms(t0) >= 40);

    feeder_stop(&f);
    livefile_free(lf);
    free(buf);
}

/* A host probing many offsets in a row must not be made to wait at each one. */
static void test_probe_storm_does_not_block(void)
{
    livefile_t *lf = new_lf(20, 200, 50, 700);
    uint8_t buf[4096];
    unsigned took[5];

    for (unsigned i = 0; i < 5; i++) {
        uint64_t t0 = now_us();
        livefile_read(lf, 0, (uint64_t)(i + 1) * 4 * MIB, buf, sizeof(buf));
        took[i] = elapsed_ms(t0);
    }
    CHECK(took[0] >= 150);
    CHECK(took[3] < 120);
    CHECK(took[4] < 120);
    livefile_free(lf);
}

/*
 * A probe leaves content in the middle of the file. Playback that reaches it
 * soon after must reproduce exactly those bytes, and no frame may straddle
 * the seam or the end of the file.
 */
static void test_junction_and_end_of_file(void)
{
    livefile_t *lf = new_lf(5, 100, 50, 5000);
    feeder_t f;
    feeder_start(&f, lf, LIVE_SRC_CLIENT, 2000, 25);
    feeder_run(&f);
    usleep(30000);

    const size_t size = 1 * MIB, seam = 512 * KIB;
    uint8_t *probe = malloc(CHUNK), *buf = malloc(size + CHUNK);

    livefile_read(lf, 1, seam, probe, CHUNK);
    memset(buf, 0xEE, size + CHUNK);
    for (size_t off = 0; off < size; off += CHUNK)
        livefile_read(lf, 1, off, buf + off, CHUNK);
    /* A read across the end: the part beyond the file is zeros. */
    livefile_read(lf, 1, size - 8 * KIB, buf + size - 8 * KIB, CHUNK);
    CHECK(all_zero(buf + size, 8 * KIB));
    livefile_read(lf, 1, size + 4096, buf + size, 4096);
    CHECK(all_zero(buf + size, 4096));

    CHECK(memcmp(buf + seam, probe, CHUNK) == 0);

    scan_t sc;
    scan_stream(buf, seam, false, &sc); /* nothing may be cut off at the seam */
    CHECK_SCAN_OK(sc);
    CHECK(sc.first_key);
    CHECK(sc.frames > 20);
    scan_stream(buf + seam, size - seam, false, &sc); /* nor at the end of the file */
    CHECK_SCAN_OK(sc);
    CHECK(sc.first_key);
    CHECK(sc.frames > 20);

    livefile_stats_t st;
    livefile_get_stats(lf, &st);
    CHECK_EQ(st.overrides, 0);
    CHECK_EQ(st.new_runs, 2);

    feeder_stop(&f);
    livefile_free(lf);
    free(probe);
    free(buf);
}

/* A probe that has gone stale is replaced by the live stream when playback gets there. */
static void test_stale_probe_is_overridden(void)
{
    livefile_t *lf = new_lf(10, 100, 50, 5000);
    feeder_t f;
    feeder_start(&f, lf, LIVE_SRC_CLIENT, 4000, 25);
    feeder_run(&f);
    usleep(30000);

    const uint64_t seam = 8 * MIB;
    const size_t before = 64 * KIB, total = 160 * KIB;
    uint8_t *probe = malloc(CHUNK), *buf = malloc(total);

    livefile_read(lf, 0, seam, probe, CHUNK);
    usleep(1150000);
    read_seq(lf, 0, seam - before, buf, total);

    livefile_stats_t st;
    livefile_get_stats(lf, &st);
    CHECK_EQ(st.overrides, 1);
    CHECK(memcmp(buf + before, probe, CHUNK) != 0);

    scan_t sc;
    scan_stream(buf, total, true, &sc);
    CHECK_SCAN_OK(sc);
    CHECK(sc.first_key);
    CHECK_EQ(sc.backward, 0); /* no step back in time at the seam */
    CHECK_EQ(sc.jumps, 0);

    feeder_stop(&f);
    livefile_free(lf);
    free(probe);
    free(buf);
}

/* When the host stops reading for a while, playback resumes at the present, not the past. */
static void test_lag_resync(void)
{
    livefile_t *lf = new_lf(20, 100, 50, 100);
    feeder_t f;
    feeder_start(&f, lf, LIVE_SRC_CLIENT, 4000, 10);
    feeder_run(&f);
    usleep(30000);

    size_t total = 12 * CHUNK;
    uint8_t *buf = malloc(total);
    read_seq(lf, 0, 0, buf, 4 * CHUNK);
    usleep(400000);
    read_seq(lf, 0, 4 * CHUNK, buf + 4 * CHUNK, 8 * CHUNK);
    unsigned live_seq = atomic_load(&f.next_seq);

    scan_t sc;
    scan_stream(buf, total, true, &sc);
    CHECK_SCAN_OK(sc);
    CHECK(sc.jumps >= 1);
    CHECK(live_seq - sc.last_seq < 60);
    livefile_stats_t st;
    livefile_get_stats(lf, &st);
    CHECK(st.resyncs >= 1);

    feeder_stop(&f);
    livefile_free(lf);
    free(buf);
}

/* Same after a pause so long that the frames the host was at are gone. */
static void test_ring_eviction_restart(void)
{
    livefile_t *lf = new_lf(20, 100, 50, 60000);
    feeder_t f;
    feeder_start(&f, lf, LIVE_SRC_CLIENT, 1000, 50);
    feeder_run(&f);
    usleep(30000);

    size_t total = 12 * CHUNK;
    uint8_t *buf = malloc(total);
    read_seq(lf, 0, 0, buf, 2 * CHUNK);
    usleep(1200000); /* more than 512 frames */
    read_seq(lf, 0, 2 * CHUNK, buf + 2 * CHUNK, 10 * CHUNK);
    unsigned live_seq = atomic_load(&f.next_seq);

    scan_t sc;
    scan_stream(buf, total, true, &sc);
    CHECK_SCAN_OK(sc);
    CHECK(sc.jumps >= 1);
    CHECK(live_seq - sc.last_seq < 300);
    livefile_stats_t st;
    livefile_get_stats(lf, &st);
    CHECK_EQ(st.resyncs, 0); /* the lag limit was out of the picture */

    feeder_stop(&f);
    livefile_free(lf);
    free(buf);
}

static void test_drain(void)
{
    livefile_t *lf = new_lf(20, 100, 50, 5000);
    feeder_t f;
    feeder_start(&f, lf, LIVE_SRC_CLIENT, 4000, 25);
    feeder_run(&f);
    usleep(30000);

    size_t total = 20 * CHUNK;
    uint8_t *buf = malloc(total);
    read_seq(lf, 0, 0, buf, 4 * CHUNK);
    livefile_drain(lf, 150);
    read_seq(lf, 0, 4 * CHUNK, buf + 4 * CHUNK, 16 * CHUNK);
    unsigned live_seq = atomic_load(&f.next_seq);

    scan_t sc;
    /* The second chunk after the call lies wholly inside the hold: padding only. */
    scan_stream(buf + 5 * CHUNK, CHUNK, false, &sc);
    CHECK_SCAN_OK(sc);
    CHECK_EQ(sc.frames, 0);

    scan_stream(buf, total, true, &sc);
    CHECK_SCAN_OK(sc);
    CHECK(sc.jumps >= 1); /* the withheld frames were skipped, not delivered late */
    CHECK(live_seq - sc.last_seq < 60);

    feeder_stop(&f);
    livefile_free(lf);
    free(buf);
}

/* Standby plays until the phone delivers a key frame, and again once the phone is gone. */
static void test_source_switch(void)
{
    livefile_t *lf = new_lf(20, 100, 50, 5000);
    feeder_t standby, phone;
    feeder_start(&standby, lf, LIVE_SRC_STANDBY, 4000, 25);
    feeder_run(&standby);
    usleep(30000);

    size_t total = 140 * CHUNK, done = 0;
    uint8_t *buf = malloc(total);
    scan_t sc;

    read_seq(lf, 0, done, buf + done, 10 * CHUNK);
    done += 10 * CHUNK;
    livefile_stats_t st;
    livefile_get_stats(lf, &st);
    CHECK_EQ(st.source, LIVE_SRC_STANDBY);
    CHECK(livefile_client_idle(lf, 0));

    feeder_start(&phone, lf, LIVE_SRC_CLIENT, 4000, 0);
    phone.no_initial_key = true; /* it has to be asked for one */
    feeder_run(&phone);
    read_seq(lf, 0, done, buf + done, 15 * CHUNK);
    done += 15 * CHUNK;
    livefile_get_stats(lf, &st);
    CHECK_EQ(st.source, LIVE_SRC_CLIENT);
    CHECK(st.aus_dropped >= 1);
    CHECK(!livefile_client_idle(lf, 500));
    scan_stream(buf, done, true, &sc);
    CHECK_SCAN_OK(sc);
    CHECK_EQ(sc.src_changes, 1);
    CHECK_EQ(sc.last_src, LIVE_SRC_CLIENT);

    feeder_stop(&phone);
    read_seq(lf, 0, done, buf + done, total - done); /* about 2.3 s of reads */
    done = total;
    livefile_get_stats(lf, &st);
    CHECK_EQ(st.source, LIVE_SRC_STANDBY);
    scan_stream(buf, done, true, &sc);
    CHECK_SCAN_OK(sc);
    CHECK_EQ(sc.src_changes, 2);
    CHECK_EQ(sc.last_src, LIVE_SRC_STANDBY);

    feeder_stop(&standby);
    livefile_free(lf);
    free(buf);
}

static void *stop_later(void *arg)
{
    usleep(50000);
    livefile_stop(arg);
    return NULL;
}

static void test_stop_unblocks_reader(void)
{
    livefile_t *lf = new_lf(1000, 2000, 50, 700);
    uint8_t buf[4096];
    pthread_t th;

    pthread_create(&th, NULL, stop_later, lf);
    uint64_t t0 = now_us();
    livefile_read(lf, 0, 0, buf, sizeof(buf));
    CHECK(elapsed_ms(t0) < 600);
    t0 = now_us();
    livefile_read(lf, 0, 4096, buf, sizeof(buf));
    CHECK(elapsed_ms(t0) < 100);
    pthread_join(th, NULL);
    livefile_free(lf);
}

/* A command-level limit overrides the per-read waits, including the key frame wait. */
static void test_wait_limit(void)
{
    livefile_t *lf = new_lf(300, 1000, 50, 700);
    uint8_t buf[4096];

    livefile_set_wait_limit(lf, now_us() + 60000);
    uint64_t t0 = now_us();
    livefile_read(lf, 0, 0, buf, sizeof(buf));        /* new position: would be 1000 ms */
    livefile_read(lf, 0, 4096, buf, sizeof(buf));     /* continuation: would be 300 ms */
    livefile_read(lf, 0, 8192, buf, sizeof(buf));
    unsigned limited = elapsed_ms(t0);
    CHECK(limited >= 40 && limited < 250);

    livefile_set_wait_limit(lf, 0);
    t0 = now_us();
    livefile_read(lf, 0, 12288, buf, sizeof(buf));
    CHECK(elapsed_ms(t0) >= 250); /* back to max_wait_ms */
    livefile_free(lf);
}

static void test_rejects_bad_input(void)
{
    livefile_cfg_t cfg = {0};
    livefile_default_tuning(&cfg.tuning);
    CHECK(livefile_new(&cfg, NULL, NULL) == NULL); /* no files */

    livefile_t *lf = new_lf(5, 5, 50, 700);
    uint8_t frame[64], buf[512];
    size_t n = make_frame(frame, LIVE_SRC_CLIENT, 0, true, true, true, 8);
    livefile_push(lf, 7, frame, n);               /* unknown source */
    livefile_push(lf, LIVE_SRC_CLIENT, frame, 0); /* empty */
    livefile_stats_t st;
    livefile_get_stats(lf, &st);
    CHECK_EQ(st.aus_in, 0);
    CHECK_EQ(st.source, -1);

    memset(buf, 0xEE, sizeof(buf));
    livefile_read(lf, 5, 0, buf, sizeof(buf)); /* no such file */
    CHECK(all_zero(buf, sizeof(buf)));
    livefile_free(lf);
}

int main(void)
{
    log_set_level(LOG_ERROR);
    RUN(test_no_stream_is_padding);
    RUN(test_sequential_playback);
    RUN(test_bare_frames_get_headers);
    RUN(test_new_position_gets_fresh_key);
    RUN(test_settles_for_old_key);
    RUN(test_probe_storm_does_not_block);
    RUN(test_junction_and_end_of_file);
    RUN(test_stale_probe_is_overridden);
    RUN(test_lag_resync);
    RUN(test_ring_eviction_restart);
    RUN(test_drain);
    RUN(test_source_switch);
    RUN(test_stop_unblocks_reader);
    RUN(test_wait_limit);
    RUN(test_rejects_bad_input);
    TEST_DONE();
}
