/*
 * The parts of the daemon that do not depend on USB: live file engine,
 * virtual disk, standby source and the network server. Shared by the daemon
 * and by the test tools that expose the same disk another way.
 */
#ifndef NBT_APP_H
#define NBT_APP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "livefile.h"
#include "net.h"
#include "standby.h"
#include "vdisk.h"

#define APP_DEFAULT_FILE_MB 4095u

typedef struct {
    uint16_t port;
    char name[64];
    char label[12];
    char serial[33];
    vdisk_file_t files[VDISK_MAX_FILES];
    unsigned nfiles;
    livefile_tuning_t tuning;
    unsigned hist_mb;
    bool standby;
} app_cfg_t;

typedef struct {
    app_cfg_t cfg;
    livefile_t *lf;
    vdisk_t *disk;
    net_t *net;
    standby_t *standby;
    /* Extra status lines from the embedding program (USB state and counters). */
    size_t (*extra_status)(void *ctx, char *buf, size_t cap);
    void *extra_ctx;
} app_t;

void app_default_cfg(app_cfg_t *cfg);

/* Parses "NAME" or "NAME:SIZE_MB" and adds the file. False when invalid or full. */
bool app_add_file(app_cfg_t *cfg, const char *spec);

/* Creates everything and starts the network server. Returns 0 or a negative errno. */
int app_start(app_t *app, const app_cfg_t *cfg);
void app_stop(app_t *app);

#endif
