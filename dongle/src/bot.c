#include "bot.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "util.h"

#define CBW_LEN 31
#define CSW_LEN 13
#define CBW_SIGNATURE 0x43425355u
#define CSW_SIGNATURE 0x53425355u
#define CBW_FLAG_IN 0x80
#define MAX_LUNS 16
#define IO_CHUNK (64u * 1024u)

enum { CSW_GOOD = 0, CSW_FAILED = 1, CSW_PHASE_ERROR = 2 };

/* Sense key / additional sense code pairs we report. */
#define SENSE_NONE 0x00, 0x00, 0x00
#define SENSE_INVALID_OPCODE 0x05, 0x20, 0x00
#define SENSE_LBA_OUT_OF_RANGE 0x05, 0x21, 0x00
#define SENSE_INVALID_FIELD 0x05, 0x24, 0x00
#define SENSE_LUN_NOT_SUPPORTED 0x05, 0x25, 0x00
#define SENSE_SAVING_NOT_SUPPORTED 0x05, 0x39, 0x00
#define SENSE_WRITE_PROTECTED 0x07, 0x27, 0x00

typedef enum {
    XFER_NONE,   /* no data phase wanted by the device */
    XFER_IN_BUF, /* reply held in b->buf */
    XFER_IN_READ /* sectors streamed from the disk */
} xfer_t;

typedef struct {
    xfer_t kind;
    size_t len;      /* XFER_IN_BUF: valid bytes in b->buf */
    uint64_t lba;    /* XFER_IN_READ */
    uint32_t blocks; /* XFER_IN_READ */
    bool failed;
} result_t;

struct bot {
    bot_transport_t tr;
    vdisk_t *disk;
    bot_identity_t id;
    uint8_t sense[3];
    uint8_t *buf; /* IO_CHUNK bytes */

    pthread_mutex_t stats_lock;
    bot_stats_t stats;
    uint8_t unknown_seen[32]; /* bitmap of opcodes already reported */
    FILE *trace;
    void (*read_hook)(void *ctx);
    void *read_hook_ctx;
};

static void set_sense(bot_t *b, uint8_t key, uint8_t asc, uint8_t ascq)
{
    b->sense[0] = key;
    b->sense[1] = asc;
    b->sense[2] = ascq;
}

static result_t fail(bot_t *b, uint8_t key, uint8_t asc, uint8_t ascq)
{
    set_sense(b, key, asc, ascq);
    return (result_t){.kind = XFER_NONE, .failed = true};
}

static result_t reply(size_t len, size_t alloc)
{
    return (result_t){.kind = XFER_IN_BUF, .len = NBT_MIN(len, alloc)};
}

static void pad_ascii(uint8_t *dst, const char *src, size_t width)
{
    size_t n = strlen(src);
    memset(dst, ' ', width);
    memcpy(dst, src, NBT_MIN(n, width));
}

/* ---- SCSI commands ------------------------------------------------------- */

static result_t cmd_inquiry(bot_t *b, const uint8_t *cb, unsigned lun)
{
    uint8_t *r = b->buf;
    size_t alloc = get_be16(cb + 3);
    bool evpd = cb[1] & 1;
    uint8_t page = cb[2];

    if (lun != 0) {
        memset(r, 0, 36);
        r[0] = 0x7F; /* no device on this logical unit */
        r[4] = 31;
        return reply(36, alloc);
    }
    if (!evpd) {
        if (page != 0)
            return fail(b, SENSE_INVALID_FIELD);
        memset(r, 0, 36);
        r[0] = 0x00; /* direct access block device */
        r[1] = 0x80; /* removable */
        r[2] = 0x02; /* SCSI-2, as the Linux gadget reports */
        r[3] = 0x02;
        r[4] = 31;
        pad_ascii(r + 8, b->id.vendor, 8);
        pad_ascii(r + 16, b->id.product, 16);
        pad_ascii(r + 32, b->id.revision, 4);
        return reply(36, alloc);
    }

    size_t serial_len = strlen(b->id.serial);
    switch (page) {
    case 0x00: /* supported pages */
        memset(r, 0, 7);
        r[1] = 0x00;
        r[3] = 3;
        r[4] = 0x00;
        r[5] = 0x80;
        r[6] = 0x83;
        return reply(7, alloc);
    case 0x80: /* unit serial number */
        memset(r, 0, 4);
        r[1] = 0x80;
        r[3] = (uint8_t)serial_len;
        memcpy(r + 4, b->id.serial, serial_len);
        return reply(4 + serial_len, alloc);
    case 0x83: { /* device identification: T10 vendor ID designator */
        size_t id_len = 8 + 16 + serial_len;
        memset(r, 0, 8);
        r[1] = 0x83;
        r[3] = (uint8_t)(4 + id_len);
        r[4] = 0x02; /* ASCII */
        r[5] = 0x01; /* T10 vendor identification */
        r[7] = (uint8_t)id_len;
        pad_ascii(r + 8, b->id.vendor, 8);
        pad_ascii(r + 16, b->id.product, 16);
        memcpy(r + 32, b->id.serial, serial_len);
        return reply(8 + id_len, alloc);
    }
    default:
        return fail(b, SENSE_INVALID_FIELD);
    }
}

static result_t cmd_request_sense(bot_t *b, const uint8_t *cb)
{
    uint8_t *r = b->buf;
    memset(r, 0, 18);
    r[0] = 0x70; /* current error, fixed format */
    r[2] = b->sense[0];
    r[7] = 10;
    r[12] = b->sense[1];
    r[13] = b->sense[2];
    set_sense(b, SENSE_NONE);
    return reply(18, cb[4]);
}

static result_t cmd_mode_sense(bot_t *b, const uint8_t *cb, bool ten)
{
    static const uint8_t caching_page[12] = {0x08, 0x0A, 0x00, 0x00, 0xFF, 0xFF,
                                             0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t *r = b->buf;
    uint8_t page = cb[2] & 0x3F;
    uint8_t control = cb[2] >> 6;
    size_t alloc = ten ? get_be16(cb + 7) : cb[4];
    size_t hdr = ten ? 8 : 4;

    if (control == 3)
        return fail(b, SENSE_SAVING_NOT_SUPPORTED);
    if (page != 0x08 && page != 0x3F)
        return fail(b, SENSE_INVALID_FIELD);

    memset(r, 0, hdr);
    memcpy(r + hdr, caching_page, sizeof(caching_page));
    if (control == 1) /* changeable values: nothing is changeable */
        memset(r + hdr + 2, 0, sizeof(caching_page) - 2);
    size_t total = hdr + sizeof(caching_page);
    if (ten) {
        put_be16(r, (uint16_t)(total - 2));
        r[3] = 0x80; /* write protected */
    } else {
        r[0] = (uint8_t)(total - 1);
        r[2] = 0x80; /* write protected */
    }
    return reply(total, alloc);
}

static result_t cmd_read(bot_t *b, uint64_t lba, uint32_t blocks)
{
    uint64_t capacity = vdisk_sectors(b->disk);
    if (lba >= capacity || blocks > capacity - lba)
        return fail(b, SENSE_LBA_OUT_OF_RANGE);
    if (blocks == 0)
        return (result_t){.kind = XFER_NONE};
    return (result_t){.kind = XFER_IN_READ, .lba = lba, .blocks = blocks};
}

static void note_unknown(bot_t *b, uint8_t op)
{
    if (b->unknown_seen[op >> 3] & (1u << (op & 7)))
        return;
    b->unknown_seen[op >> 3] |= (uint8_t)(1u << (op & 7));
    LOGW("unsupported SCSI command 0x%02X", op);
}

static result_t scsi_exec(bot_t *b, const uint8_t *cb, unsigned lun)
{
    uint8_t op = cb[0];
    uint8_t *r = b->buf;
    uint64_t capacity = vdisk_sectors(b->disk);

    if (op == 0x03)
        return cmd_request_sense(b, cb);
    /* Sense data describes the previous command only; any other command discards it. */
    set_sense(b, SENSE_NONE);
    if (op == 0x12)
        return cmd_inquiry(b, cb, lun);
    if (lun != 0)
        return fail(b, SENSE_LUN_NOT_SUPPORTED);

    switch (op) {
    case 0x00: /* TEST UNIT READY */
    case 0x1B: /* START STOP UNIT */
    case 0x1E: /* PREVENT ALLOW MEDIUM REMOVAL */
    case 0x2F: /* VERIFY(10) */
    case 0x35: /* SYNCHRONIZE CACHE(10) */
    case 0x91: /* SYNCHRONIZE CACHE(16) */
        return (result_t){.kind = XFER_NONE};

    case 0x1A:
        return cmd_mode_sense(b, cb, false);
    case 0x5A:
        return cmd_mode_sense(b, cb, true);

    case 0x25: /* READ CAPACITY(10) */
        put_be32(r, capacity - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)(capacity - 1));
        put_be32(r + 4, VDISK_SECTOR);
        return reply(8, 8);

    case 0x9E: /* SERVICE ACTION IN(16) */
        if ((cb[1] & 0x1F) != 0x10)
            return fail(b, SENSE_INVALID_FIELD);
        memset(r, 0, 32);
        put_be64(r, capacity - 1);
        put_be32(r + 8, VDISK_SECTOR);
        return reply(32, get_be32(cb + 10));

    case 0x23: /* READ FORMAT CAPACITIES */
        memset(r, 0, 12);
        r[3] = 8;
        put_be32(r + 4, (uint32_t)capacity);
        put_be32(r + 8, VDISK_SECTOR);
        r[8] = 0x02; /* formatted media */
        return reply(12, get_be16(cb + 7));

    case 0xA0: /* REPORT LUNS */
        memset(r, 0, 16);
        put_be32(r, 8);
        return reply(16, get_be32(cb + 6));

    case 0x08: { /* READ(6) */
        uint32_t lba = ((uint32_t)(cb[1] & 0x1F) << 16) | get_be16(cb + 2);
        return cmd_read(b, lba, cb[4] ? cb[4] : 256);
    }
    case 0x28: /* READ(10) */
        return cmd_read(b, get_be32(cb + 2), get_be16(cb + 7));
    case 0xA8: /* READ(12) */
        return cmd_read(b, get_be32(cb + 2), get_be32(cb + 6));
    case 0x88: /* READ(16) */
        return cmd_read(b, get_be64(cb + 2), get_be32(cb + 10));

    case 0x0A: /* WRITE(6) */
    case 0x2A: /* WRITE(10) */
    case 0x2E: /* WRITE AND VERIFY(10) */
    case 0xAA: /* WRITE(12) */
    case 0x8A: /* WRITE(16) */
    case 0x04: /* FORMAT UNIT */
        return fail(b, SENSE_WRITE_PROTECTED);

    default:
        note_unknown(b, op);
        return fail(b, SENSE_INVALID_OPCODE);
    }
}

/* ---- transport phases ---------------------------------------------------- */

/*
 * Reads and discards the host's data phase. Each request asks for exactly
 * what is still expected: a longer one would only complete on a short packet,
 * which a host that sends whole sectors never produces.
 */
static int drain_out(bot_t *b, uint32_t len)
{
    while (len > 0) {
        int n = b->tr.recv(b->tr.ctx, b->buf, NBT_MIN(len, IO_CHUNK));
        if (n < 0)
            return n;
        if (n == 0 || (uint32_t)n >= len)
            break;
        len -= (uint32_t)n;
    }
    return 0;
}

/*
 * Sends the data-in phase: dev_len bytes of real data (the reply in b->buf or
 * sectors from the disk), then zeros up to the host_len the host asked for.
 *
 * It must reach the host as ONE transfer. A packet shorter than the endpoint's
 * maximum packet size ends a transfer, so everything is written in pieces of
 * IO_CHUNK bytes, a multiple of every bulk packet size, and only the last
 * piece may be shorter. Writing a short reply and its fill bytes separately
 * would end the data phase after the reply and leave the fill bytes to be
 * taken for the status.
 */
static int send_data_in(bot_t *b, const result_t *res, uint32_t dev_len, uint32_t host_len)
{
    for (uint32_t done = 0; done < host_len;) {
        uint32_t n = NBT_MIN(host_len - done, IO_CHUNK);
        uint32_t valid = done < dev_len ? NBT_MIN(n, dev_len - done) : 0;

        if (res->kind == XFER_IN_READ && valid > 0) {
            uint32_t sectors = (valid + VDISK_SECTOR - 1) / VDISK_SECTOR;
            vdisk_read(b->disk, res->lba + done / VDISK_SECTOR, sectors, b->buf);
        }
        /* A reply in b->buf is shorter than one piece, so it is all in the first one. */
        if (valid < n)
            memset(b->buf + valid, 0, n - valid);
        int rc = b->tr.send(b->tr.ctx, b->buf, n);
        if (rc < 0)
            return rc;
        done += n;
    }
    return 0;
}

static void account(bot_t *b, uint8_t op, const result_t *res)
{
    pthread_mutex_lock(&b->stats_lock);
    b->stats.commands++;
    if (res->failed)
        b->stats.failed++;
    if (res->kind == XFER_IN_READ) {
        b->stats.reads++;
        b->stats.read_sectors += res->blocks;
    }
    memmove(b->stats.last_ops + 1, b->stats.last_ops, sizeof(b->stats.last_ops) - 1);
    b->stats.last_ops[0] = op;
    pthread_mutex_unlock(&b->stats_lock);
}

// @MX:WARN: [AUTO] Blocks in transport I/O and, through vdisk_read, in the live file engine.
// @MX:REASON: A reply that takes longer than the host's command timeout (4 s documented for
//             QNX 6.6) makes the host reset or drop the device; keep every wait bounded.
int bot_run_once(bot_t *b)
{
    uint8_t cbw[CBW_LEN];
    int n = b->tr.recv(b->tr.ctx, b->buf, IO_CHUNK);
    if (n < 0)
        return n;
    if (n != CBW_LEN || get_le32(b->buf) != CBW_SIGNATURE) {
        LOGW("invalid command block (%d bytes)", n);
        pthread_mutex_lock(&b->stats_lock);
        b->stats.invalid++;
        pthread_mutex_unlock(&b->stats_lock);
        b->tr.stall(b->tr.ctx);
        return 0;
    }
    memcpy(cbw, b->buf, CBW_LEN);

    uint32_t tag = get_le32(cbw + 4);
    uint32_t host_len = get_le32(cbw + 8);
    bool host_in = cbw[12] & CBW_FLAG_IN;
    unsigned lun = cbw[13] & 0x0F;
    unsigned cb_len = cbw[14];
    const uint8_t *cb = cbw + 15;

    if ((cbw[12] & ~CBW_FLAG_IN) || cbw[13] >= MAX_LUNS || cb_len < 1 || cb_len > 16) {
        LOGW("command block not meaningful");
        pthread_mutex_lock(&b->stats_lock);
        b->stats.invalid++;
        pthread_mutex_unlock(&b->stats_lock);
        b->tr.stall(b->tr.ctx);
        return 0;
    }

    uint64_t t0 = now_us();
    result_t res = scsi_exec(b, cb, lun);
    account(b, cb[0], &res);

    uint8_t status = res.failed ? CSW_FAILED : CSW_GOOD;
    uint32_t residue = host_len;
    int rc = 0;

    if (host_len > 0 && !host_in) {
        /* The host sends data. We never accept any; read it and throw it away. */
        if (res.kind != XFER_NONE) {
            status = CSW_PHASE_ERROR; /* we wanted to send, the host wants to send */
            set_sense(b, SENSE_INVALID_OPCODE);
        }
        rc = drain_out(b, host_len);
    } else if (host_len > 0) {
        uint32_t dev_len = 0;
        if (res.kind == XFER_IN_BUF) {
            dev_len = (uint32_t)NBT_MIN(res.len, (size_t)host_len);
        } else if (res.kind == XFER_IN_READ) {
            uint64_t want = (uint64_t)res.blocks * VDISK_SECTOR;
            if (want > host_len)
                status = CSW_PHASE_ERROR; /* the host asked for less than the command implies */
            dev_len = (uint32_t)NBT_MIN(want, (uint64_t)host_len);
            if (b->read_hook)
                b->read_hook(b->read_hook_ctx);
        }
        /*
         * The host always gets the full length it asked for, with a residue
         * telling how much of it was fill. Every host handles that; not every
         * host recovers from the alternative, a stalled endpoint.
         */
        rc = send_data_in(b, &res, dev_len, host_len);
        residue = host_len - dev_len;
    } else if (res.kind != XFER_NONE && !res.failed) {
        status = CSW_PHASE_ERROR; /* data to send but the host expects none */
    }
    if (rc < 0)
        return rc;

    uint8_t csw[CSW_LEN];
    put_le32(csw, CSW_SIGNATURE);
    put_le32(csw + 4, tag);
    put_le32(csw + 8, residue);
    csw[12] = status;
    rc = b->tr.send(b->tr.ctx, csw, CSW_LEN);

    if (b->trace) {
        uint64_t t1 = now_us();
        if (res.kind == XFER_IN_READ)
            fprintf(b->trace, "%llu.%06llu READ lba=%llu n=%u ms=%llu\n",
                    (unsigned long long)(t0 / 1000000u), (unsigned long long)(t0 % 1000000u),
                    (unsigned long long)res.lba, res.blocks,
                    (unsigned long long)((t1 - t0) / 1000u));
        else
            fprintf(b->trace, "%llu.%06llu OP 0x%02X len=%u status=%u\n",
                    (unsigned long long)(t0 / 1000000u), (unsigned long long)(t0 % 1000000u),
                    cb[0], host_len, status);
        fflush(b->trace);
    }
    return rc < 0 ? rc : 0;
}

/* ---- lifecycle ----------------------------------------------------------- */

bot_t *bot_new(const bot_transport_t *tr, vdisk_t *disk, const bot_identity_t *id)
{
    bot_t *b = calloc(1, sizeof(*b));
    if (!b)
        return NULL;
    b->buf = malloc(IO_CHUNK);
    if (!b->buf) {
        free(b);
        return NULL;
    }
    b->tr = *tr;
    b->disk = disk;
    b->id = *id;
    pthread_mutex_init(&b->stats_lock, NULL);
    return b;
}

void bot_free(bot_t *b)
{
    if (!b)
        return;
    pthread_mutex_destroy(&b->stats_lock);
    free(b->buf);
    free(b);
}

void bot_reset(bot_t *b)
{
    set_sense(b, SENSE_NONE);
    pthread_mutex_lock(&b->stats_lock);
    b->stats.resets++;
    pthread_mutex_unlock(&b->stats_lock);
}

void bot_get_stats(bot_t *b, bot_stats_t *st)
{
    pthread_mutex_lock(&b->stats_lock);
    *st = b->stats;
    pthread_mutex_unlock(&b->stats_lock);
}

void bot_set_trace(bot_t *b, FILE *f)
{
    b->trace = f;
}

void bot_set_read_hook(bot_t *b, void (*fn)(void *ctx), void *ctx)
{
    b->read_hook = fn;
    b->read_hook_ctx = ctx;
}
