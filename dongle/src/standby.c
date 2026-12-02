#include "standby.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

#include "h264.h"
#include "log.h"
#include "util.h"

#include "standby_clip.inc"

#define MAX_CLIP_AUS 256
#define CLIENT_IDLE_MS 1500 /* take over after the phone has been silent this long */

struct standby {
    livefile_t *lf;
    pthread_t thread;
    atomic_bool stop;
    size_t au_off[MAX_CLIP_AUS + 1]; /* unit i spans [au_off[i], au_off[i + 1]) */
    unsigned count;
};

/* The clip is encoded with one delimiter per access unit; split on those. */
static void split_clip(standby_t *s)
{
    size_t pos = 0;
    h264_nal_t nal;
    while (h264_next_nal(standby_clip, sizeof(standby_clip), &pos, &nal)) {
        if (nal.type == H264_NAL_AUD && s->count < MAX_CLIP_AUS)
            s->au_off[s->count++] = nal.start;
    }
    s->au_off[s->count] = sizeof(standby_clip);
}

static void *standby_loop(void *arg)
{
    standby_t *s = arg;
    const long period_ns = 1000000000L / STANDBY_FPS;
    struct timespec next;
    unsigned idx = 0;

    clock_gettime(CLOCK_MONOTONIC, &next);
    while (!atomic_load(&s->stop)) {
        next.tv_nsec += period_ns;
        if (next.tv_nsec >= 1000000000L) {
            next.tv_sec++;
            next.tv_nsec -= 1000000000L;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);

        if (!livefile_client_idle(s->lf, CLIENT_IDLE_MS)) {
            idx = 0; /* resume with the key frame once the phone goes quiet */
            continue;
        }
        livefile_push(s->lf, LIVE_SRC_STANDBY, standby_clip + s->au_off[idx],
                      s->au_off[idx + 1] - s->au_off[idx]);
        idx = (idx + 1) % s->count;
    }
    return NULL;
}

standby_t *standby_start(livefile_t *lf)
{
    standby_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->lf = lf;
    split_clip(s);
    if (s->count == 0 || pthread_create(&s->thread, NULL, standby_loop, s) != 0) {
        LOGE("standby clip unusable");
        free(s);
        return NULL;
    }
    LOGD("standby clip: %u frames at %d fps", s->count, STANDBY_FPS);
    return s;
}

void standby_stop(standby_t *s)
{
    if (!s)
        return;
    atomic_store(&s->stop, true);
    pthread_join(s->thread, NULL);
    free(s);
}
