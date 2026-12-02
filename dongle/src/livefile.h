/*
 * Live file engine.
 *
 * A "live file" has a fixed size but no stored content. Its bytes are decided
 * the first time the USB host reads them: they are taken from the newest
 * H.264 access units, and whatever the stream cannot fill in time is padding
 * that decoders skip. Once served, a byte range stays stable for re-reads.
 */
#ifndef NBT_LIVEFILE_H
#define NBT_LIVEFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LIVEFILE_MAX_FILES 8

/* Stream sources. The client wins; standby fills in while it is silent. */
enum { LIVE_SRC_STANDBY = 0, LIVE_SRC_CLIENT = 1 };

typedef struct {
    unsigned max_wait_ms; /* a read waits this long for live data, then pads */
    unsigned idr_wait_ms; /* a new read position waits this long for a fresh key frame */
    unsigned fresh_ms;    /* a key frame younger than this needs no new request */
    unsigned cushion_ms;  /* start new read positions this far behind live */
    unsigned max_lag_ms;  /* jump to the newest key frame when further behind */
    int pad_mode;         /* H264_PAD_FILLER or H264_PAD_ZEROS */
} livefile_tuning_t;

typedef struct {
    livefile_tuning_t tuning;
    size_t hist_bytes; /* bytes kept per read position for re-reads */
    unsigned nfiles;
    uint64_t file_size[LIVEFILE_MAX_FILES];
} livefile_cfg_t;

typedef struct {
    uint64_t reads;
    uint64_t bytes_live; /* stream bytes served for the first time */
    uint64_t bytes_pad;  /* padding served */
    uint64_t bytes_hist; /* bytes repeated from history */
    uint64_t new_runs;   /* reads that started a new read position */
    uint64_t resyncs;    /* jumps to a newer key frame because of lag */
    uint64_t overrides;  /* stale probe ranges replaced by the live stream */
    uint64_t key_requests;
    uint64_t aus_in;
    uint64_t aus_dropped;
    unsigned last_file;
    uint64_t last_off;
    unsigned serve_delay_ms; /* smoothed arrival-to-serve delay of frames */
    int source;
} livefile_stats_t;

typedef struct livefile livefile_t;

void livefile_default_tuning(livefile_tuning_t *t);

/* request_key is called with internal locks held and must not block. */
livefile_t *livefile_new(const livefile_cfg_t *cfg, void (*request_key)(void *ctx), void *ctx);
void livefile_free(livefile_t *lf);

/* Adds one access unit (Annex-B). Parameter-set-only buffers are remembered. */
void livefile_push(livefile_t *lf, int source, const uint8_t *au, size_t len);

/* True when the client has not delivered a frame for idle_ms. */
bool livefile_client_idle(livefile_t *lf, unsigned idle_ms);

/*
 * Fills out with len bytes of file `file` starting at off. Never fails; may
 * block for up to max_wait_ms (idr_wait_ms at a new read position).
 */
void livefile_read(livefile_t *lf, unsigned file, uint64_t off, uint8_t *out, size_t len);

void livefile_set_tuning(livefile_t *lf, const livefile_tuning_t *t);
void livefile_get_tuning(livefile_t *lf, livefile_tuning_t *t);
void livefile_get_stats(livefile_t *lf, livefile_stats_t *st);

/*
 * Withholds frames for ms (at most 5000) and then restarts every reader at a
 * fresh key frame. The player keeps playing what it has buffered meanwhile,
 * so this removes latency that built up inside the player.
 */
void livefile_drain(livefile_t *lf, unsigned ms);

/*
 * No read waits past abs_us (monotonic microseconds, see now_us) from now on;
 * 0 removes the limit. The USB layer sets this once per command, so that a
 * command made of many internal reads still completes well inside the host's
 * command timeout whatever the tuning values are.
 */
void livefile_set_wait_limit(livefile_t *lf, uint64_t abs_us);

/* Makes blocked and future reads return immediately (shutdown). */
void livefile_stop(livefile_t *lf);

#endif
