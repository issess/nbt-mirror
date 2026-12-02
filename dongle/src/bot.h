/*
 * USB Mass Storage Bulk-Only Transport with the SCSI transparent command set
 * of a read-only removable disk. The transport is abstract so the same code
 * runs over FunctionFS on the dongle and over a socket pair in tests.
 */
#ifndef NBT_BOT_H
#define NBT_BOT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "vdisk.h"

typedef struct {
    /* Sends len bytes on bulk-IN. Returns 0 or a negative errno. */
    int (*send)(void *ctx, const uint8_t *buf, size_t len);
    /* Receives one bulk-OUT transfer of at most cap bytes. Returns its length or a negative errno. */
    int (*recv)(void *ctx, uint8_t *buf, size_t cap);
    /* Halts both bulk endpoints (invalid command block). */
    void (*stall)(void *ctx);
    void *ctx;
} bot_transport_t;

typedef struct {
    char vendor[9];
    char product[17];
    char revision[5];
    char serial[33];
} bot_identity_t;

typedef struct {
    uint64_t commands;
    uint64_t reads;
    uint64_t read_sectors;
    uint64_t failed;   /* commands answered with CHECK CONDITION */
    uint64_t invalid;  /* malformed command blocks */
    uint64_t resets;
    uint8_t last_ops[8]; /* most recent opcodes, newest first */
} bot_stats_t;

typedef struct bot bot_t;

bot_t *bot_new(const bot_transport_t *tr, vdisk_t *disk, const bot_identity_t *id);
void bot_free(bot_t *b);

/*
 * Handles one command: command block, data phase, status. Returns 0 when the
 * cycle finished (successfully or not from the host's point of view) and a
 * negative errno when the transport failed.
 */
int bot_run_once(bot_t *b);

/* Bulk-Only Mass Storage Reset. */
void bot_reset(bot_t *b);

void bot_get_stats(bot_t *b, bot_stats_t *st);

/*
 * fn is called at the start of every command that reads sectors, before the
 * first one is fetched. Lets the owner bound the time the whole command takes.
 */
void bot_set_read_hook(bot_t *b, void (*fn)(void *ctx), void *ctx);

/* Writes one line per command to f (NULL disables). */
void bot_set_trace(bot_t *b, FILE *f);

#endif
