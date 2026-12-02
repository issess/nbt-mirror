/*
 * FunctionFS side of the mass storage function: descriptors, control
 * requests on ep0, and the bulk endpoints as a bot_transport_t.
 */
#ifndef NBT_FFS_H
#define NBT_FFS_H

#include <pthread.h>
#include <stdbool.h>

#include "bot.h"

enum {
    FFS_UNBOUND = 0, /* gadget not bound to a controller */
    FFS_BOUND,       /* bound, host has not configured us (or cable unplugged) */
    FFS_ENABLED,     /* configured by the host */
    FFS_SUSPENDED,   /* configured, bus suspended */
};

typedef struct ffs ffs_t;

/* Opens ep0 in dir, writes descriptors and strings, opens the bulk endpoints. */
ffs_t *ffs_open(const char *dir);
void ffs_close(ffs_t *f);

/* Starts the ep0 event thread. io_thread is interrupted on a mass storage reset. */
int ffs_start(ffs_t *f, pthread_t io_thread);

/* Waits until the host has configured the device. False on timeout or stop. */
bool ffs_wait_enabled(ffs_t *f, unsigned timeout_ms);

/* True once after each Bulk-Only Mass Storage Reset. */
bool ffs_take_reset(ffs_t *f);

int ffs_state(ffs_t *f);
const char *ffs_state_name(int state);

void ffs_get_transport(ffs_t *f, bot_transport_t *tr);

/* Unblocks waiters and makes the event thread exit. */
void ffs_stop(ffs_t *f);

#endif
