/*
 * Bulk-Only Transport and SCSI tests. The transport is a mock that behaves
 * like a pair of USB bulk endpoints as seen from the device: transfers queued
 * by the "host" are handed out by recv, everything sent is captured, and a
 * receive request that real hardware would leave waiting forever is an error.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "bot.h"
#include "log.h"
#include "test_util.h"
#include "util.h"

#define SEC VDISK_SECTOR
#define MAX_SENDS 256
#define CAPTURE_MAX (2u << 20)
#define FILE_SIZE (2u << 20)

/* ---- mock transport ------------------------------------------------------ */

typedef struct {
    uint8_t *data;
    size_t len, off;
} out_xfer_t;

typedef struct {
    out_xfer_t out[8];
    unsigned out_count, out_next;
    uint8_t *in;
    size_t in_len;
    size_t in_sizes[MAX_SENDS]; /* length of every bulk-IN write, in order */
    unsigned in_count;
    unsigned stalls;
    unsigned would_block; /* receive requests that could never complete */
    int fail_recv;        /* errno to fail the next receive with */
} mock_t;

/* Maximum packet size of the bulk endpoints: 64 full speed, 512 high speed, 1024 SuperSpeed. */
static unsigned g_max_packet = 512;

static int mock_send(void *ctx, const uint8_t *buf, size_t len)
{
    mock_t *m = ctx;
    if (m->in_len + len > CAPTURE_MAX || m->in_count == MAX_SENDS)
        return -ENOSPC;
    m->in_sizes[m->in_count++] = len;
    memcpy(m->in + m->in_len, buf, len);
    m->in_len += len;
    return 0;
}

static int mock_recv(void *ctx, uint8_t *buf, size_t cap)
{
    mock_t *m = ctx;
    if (m->fail_recv) {
        int e = m->fail_recv;
        m->fail_recv = 0;
        return -e;
    }
    if (m->out_next >= m->out_count) {
        m->would_block++;
        return -ETIMEDOUT;
    }
    out_xfer_t *x = &m->out[m->out_next];
    size_t left = x->len - x->off;
    /*
     * A request completes when it is full or a short packet arrives. A host
     * transfer made of full packets only never produces the latter.
     */
    if (cap > left && x->len % g_max_packet == 0) {
        m->would_block++;
        return -ETIMEDOUT;
    }
    size_t n = NBT_MIN(cap, left);
    memcpy(buf, x->data + x->off, n);
    x->off += n;
    if (x->off == x->len)
        m->out_next++;
    return (int)n;
}

static void mock_stall(void *ctx)
{
    ((mock_t *)ctx)->stalls++;
}

static void mock_reset(mock_t *m)
{
    for (unsigned i = 0; i < m->out_count; i++)
        free(m->out[i].data);
    m->out_count = m->out_next = 0;
    m->in_len = 0;
    m->in_count = 0;
    m->stalls = m->would_block = 0;
}

static void mock_queue(mock_t *m, const uint8_t *data, size_t len)
{
    out_xfer_t *x = &m->out[m->out_count++];
    x->data = malloc(len ? len : 1);
    if (len)
        memcpy(x->data, data, len);
    x->len = len;
    x->off = 0;
}

/* ---- fixture ------------------------------------------------------------- */

static uint8_t pattern(uint64_t off)
{
    return (uint8_t)((off * 2654435761u >> 11) ^ (off >> 16));
}

static void read_file(void *ctx, unsigned file, uint64_t off, uint8_t *out, size_t len)
{
    (void)ctx;
    (void)file;
    for (size_t i = 0; i < len; i++)
        out[i] = pattern(off + i);
}

static mock_t g_mock;
static vdisk_t *g_disk;
static bot_t *g_bot;
static uint32_t g_tag = 0x1000;

typedef struct {
    int rc;          /* return value of bot_run_once */
    const uint8_t *data;
    size_t data_len; /* bytes of the data-in phase */
    bool have_csw;
    uint32_t residue;
    uint8_t status;
} outcome_t;

/* Runs one command cycle as the host would drive it. */
static outcome_t run_cmd(const uint8_t *cb, unsigned cb_len, uint32_t xfer_len, bool in,
                         unsigned lun, const uint8_t *out_data)
{
    uint8_t cbw[31] = {0};
    outcome_t o = {0};

    mock_reset(&g_mock);
    put_le32(cbw, 0x43425355u);
    put_le32(cbw + 4, ++g_tag);
    put_le32(cbw + 8, xfer_len);
    cbw[12] = in ? 0x80 : 0x00;
    cbw[13] = (uint8_t)lun;
    cbw[14] = (uint8_t)cb_len;
    memcpy(cbw + 15, cb, cb_len);
    mock_queue(&g_mock, cbw, sizeof(cbw));
    if (out_data)
        mock_queue(&g_mock, out_data, xfer_len);

    o.rc = bot_run_once(g_bot);

    /*
     * Read the bulk-IN side the way a host controller does. The data phase is
     * one transfer of xfer_len bytes, and a packet shorter than the maximum
     * packet size ends a transfer wherever it occurs. The status is whatever
     * the next transfer delivers.
     */
    unsigned i = 0;
    size_t got = 0;
    if (in && xfer_len > 0) {
        while (i < g_mock.in_count && got < xfer_len) {
            size_t n = g_mock.in_sizes[i++];
            got += n;
            if (n == 0 || n % g_max_packet != 0)
                break;
        }
    }
    o.data = g_mock.in;
    o.data_len = got;
    if (i + 1 == g_mock.in_count && g_mock.in_sizes[i] == 13) {
        const uint8_t *csw = g_mock.in + got;
        if (get_le32(csw) == 0x53425355u && get_le32(csw + 4) == g_tag) {
            o.have_csw = true;
            o.residue = get_le32(csw + 8);
            o.status = csw[12];
        }
    }
    return o;
}

static outcome_t cmd_in(const uint8_t *cb, unsigned cb_len, uint32_t xfer_len)
{
    return run_cmd(cb, cb_len, xfer_len, true, 0, NULL);
}

static outcome_t cmd_none(const uint8_t *cb, unsigned cb_len)
{
    return run_cmd(cb, cb_len, 0, false, 0, NULL);
}

/* Expects a clean cycle with exactly xfer_len bytes of data and the given status. */
#define CHECK_CYCLE(o, xfer_len, want_status)                                 \
    do {                                                                      \
        CHECK_EQ((o).rc, 0);                                                  \
        CHECK((o).have_csw);                                                  \
        CHECK_EQ((o).data_len, xfer_len);                                     \
        CHECK_EQ((o).status, want_status);                                    \
        CHECK_EQ(g_mock.stalls, 0);                                           \
        CHECK_EQ(g_mock.would_block, 0);                                      \
        CHECK_EQ(g_mock.out_next, g_mock.out_count); /* host data consumed */ \
    } while (0)

static void request_sense(uint8_t *key, uint8_t *asc)
{
    static const uint8_t cb[6] = {0x03, 0, 0, 0, 18, 0};
    outcome_t o = cmd_in(cb, 6, 18);
    CHECK_CYCLE(o, 18, 0);
    *key = *asc = 0xFF;
    if (o.have_csw && o.data_len == 18) {
        CHECK_EQ(o.data[0], 0x70);
        CHECK_EQ(o.data[7], 10);
        *key = o.data[2];
        *asc = o.data[12];
    }
}

/* ---- tests --------------------------------------------------------------- */

static void test_inquiry(void)
{
    static const uint8_t cb[6] = {0x12, 0, 0, 0, 36, 0};
    outcome_t o = cmd_in(cb, 6, 36);
    CHECK_CYCLE(o, 36, 0);
    CHECK_EQ(o.residue, 0);
    CHECK_EQ(o.data[0], 0x00);        /* disk */
    CHECK_EQ(o.data[1], 0x80);        /* removable */
    CHECK_EQ(o.data[4], 31);
    CHECK(memcmp(o.data + 8, "TESTVEND", 8) == 0);
    CHECK(memcmp(o.data + 16, "Test Product    ", 16) == 0);
    CHECK(memcmp(o.data + 32, "1.23", 4) == 0);

    /* A host that asks for more gets the reply, fill bytes and a residue; never a stall. */
    static const uint8_t cb255[6] = {0x12, 0, 0, 0, 255, 0};
    o = cmd_in(cb255, 6, 255);
    CHECK_CYCLE(o, 255, 0);
    CHECK_EQ(o.residue, 255 - 36);
    CHECK_EQ(o.data[4], 31);

    /* And one that asks for less gets the head of it. */
    static const uint8_t cb5[6] = {0x12, 0, 0, 0, 5, 0};
    o = cmd_in(cb5, 6, 5);
    CHECK_CYCLE(o, 5, 0);
    CHECK_EQ(o.residue, 0);

    /* Other logical units do not exist. */
    o = run_cmd(cb, 6, 36, true, 1, NULL);
    CHECK_CYCLE(o, 36, 0);
    CHECK_EQ(o.data[0], 0x7F);
}

static void test_inquiry_vpd(void)
{
    static const uint8_t pages[6] = {0x12, 1, 0x00, 0, 255, 0};
    outcome_t o = cmd_in(pages, 6, 255);
    CHECK_CYCLE(o, 255, 0);
    CHECK_EQ(o.data[3], 3);
    CHECK_EQ(o.data[5], 0x80);
    CHECK_EQ(o.data[6], 0x83);

    static const uint8_t serial[6] = {0x12, 1, 0x80, 0, 255, 0};
    o = cmd_in(serial, 6, 255);
    CHECK_CYCLE(o, 255, 0);
    CHECK_EQ(o.data[1], 0x80);
    CHECK_EQ(o.data[3], 9);
    CHECK(memcmp(o.data + 4, "SERIAL123", 9) == 0);
    CHECK_EQ(o.residue, 255 - 13);

    static const uint8_t ident[6] = {0x12, 1, 0x83, 0, 255, 0};
    o = cmd_in(ident, 6, 255);
    CHECK_CYCLE(o, 255, 0);
    CHECK_EQ(o.data[1], 0x83);
    CHECK(memcmp(o.data + 32, "SERIAL123", 9) == 0);

    static const uint8_t bad[6] = {0x12, 1, 0xB0, 0, 255, 0};
    o = cmd_in(bad, 6, 255);
    CHECK_CYCLE(o, 255, 1);
    CHECK_EQ(o.residue, 255);
    uint8_t key, asc;
    request_sense(&key, &asc);
    CHECK_EQ(key, 0x05);
    CHECK_EQ(asc, 0x24);
}

static void test_capacity(void)
{
    uint64_t sectors = vdisk_sectors(g_disk);

    static const uint8_t rc10[10] = {0x25};
    outcome_t o = cmd_in(rc10, 10, 8);
    CHECK_CYCLE(o, 8, 0);
    CHECK_EQ(get_be32(o.data), sectors - 1);
    CHECK_EQ(get_be32(o.data + 4), 512);

    static const uint8_t rc16[16] = {0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0};
    o = cmd_in(rc16, 16, 32);
    CHECK_CYCLE(o, 32, 0);
    CHECK_EQ(get_be64(o.data), sectors - 1);
    CHECK_EQ(get_be32(o.data + 8), 512);

    static const uint8_t rfc[10] = {0x23, 0, 0, 0, 0, 0, 0, 0, 252, 0};
    o = cmd_in(rfc, 10, 252);
    CHECK_CYCLE(o, 252, 0);
    CHECK_EQ(o.data[3], 8);
    CHECK_EQ(get_be32(o.data + 4), sectors);
    CHECK_EQ(o.data[8], 0x02);
    CHECK_EQ(o.residue, 240);

    static const uint8_t luns[12] = {0xA0, 0, 0, 0, 0, 0, 0, 0, 0, 16, 0, 0};
    o = cmd_in(luns, 12, 16);
    CHECK_CYCLE(o, 16, 0);
    CHECK_EQ(get_be32(o.data), 8);
}

static void test_mode_sense_reports_write_protect(void)
{
    static const uint8_t ms6[6] = {0x1A, 0, 0x3F, 0, 192, 0};
    outcome_t o = cmd_in(ms6, 6, 192);
    CHECK_CYCLE(o, 192, 0);
    CHECK_EQ(o.data[0], 4 + 12 - 1);
    CHECK(o.data[2] & 0x80);
    CHECK_EQ(o.data[4], 0x08);

    static const uint8_t ms10[10] = {0x5A, 0, 0x08, 0, 0, 0, 0, 0, 192, 0};
    o = cmd_in(ms10, 10, 192);
    CHECK_CYCLE(o, 192, 0);
    CHECK_EQ(get_be16(o.data), 8 + 12 - 2);
    CHECK(o.data[3] & 0x80);

    static const uint8_t unknown_page[6] = {0x1A, 0, 0x1C, 0, 192, 0};
    o = cmd_in(unknown_page, 6, 192);
    CHECK_CYCLE(o, 192, 1);
}

static void test_no_data_commands(void)
{
    static const uint8_t tur[6] = {0x00};
    static const uint8_t start_stop[6] = {0x1B, 0, 0, 0, 1, 0};
    static const uint8_t prevent[6] = {0x1E, 0, 0, 0, 1, 0};
    static const uint8_t sync[10] = {0x35};
    const uint8_t *cmds[] = {tur, start_stop, prevent, sync};
    const unsigned lens[] = {6, 6, 6, 10};

    for (unsigned i = 0; i < 4; i++) {
        outcome_t o = cmd_none(cmds[i], lens[i]);
        CHECK_CYCLE(o, 0, 0);
        CHECK_EQ(o.residue, 0);
    }
}

static void check_read(const uint8_t *cb, unsigned cb_len, uint64_t lba, uint32_t count)
{
    uint32_t bytes = count * SEC;
    uint8_t *want = malloc(bytes);
    vdisk_read(g_disk, lba, count, want);
    outcome_t o = cmd_in(cb, cb_len, bytes);
    CHECK_CYCLE(o, bytes, 0);
    CHECK_EQ(o.residue, 0);
    CHECK(o.data_len == bytes && memcmp(o.data, want, bytes) == 0);
    free(want);
}

static void test_reads(void)
{
    uint64_t data = vdisk_first_data_sector(g_disk);

    uint8_t r10[10] = {0x28};
    put_be16(r10 + 7, 1);
    check_read(r10, 10, 0, 1); /* the partition table */
    CHECK_EQ(g_mock.in[510], 0x55);
    CHECK_EQ(g_mock.in[511], 0xAA);

    /* Larger than one internal chunk, starting in the metadata and ending in file data. */
    put_be32(r10 + 2, (uint32_t)(data - 40));
    put_be16(r10 + 7, 300);
    check_read(r10, 10, data - 40, 300);

    /* File content arrives intact. */
    put_be32(r10 + 2, (uint32_t)(data + 7));
    put_be16(r10 + 7, 16);
    check_read(r10, 10, data + 7, 16);
    int diff = 0;
    for (unsigned i = 0; i < 16 * SEC; i++)
        diff += g_mock.in[i] != pattern(7 * SEC + i);
    CHECK_EQ(diff, 0);

    uint8_t r6[6] = {0x08, 0, 0, 5, 3, 0};
    check_read(r6, 6, 5, 3);

    uint8_t r12[12] = {0xA8};
    put_be32(r12 + 2, (uint32_t)data);
    put_be32(r12 + 6, 9);
    check_read(r12, 12, data, 9);

    uint8_t r16[16] = {0x88};
    put_be64(r16 + 2, data + 100);
    put_be32(r16 + 10, 33);
    check_read(r16, 16, data + 100, 33);

    /* Zero blocks is a valid request for nothing. */
    put_be32(r10 + 2, 0);
    put_be16(r10 + 7, 0);
    outcome_t o = cmd_none(r10, 10);
    CHECK_CYCLE(o, 0, 0);
}

static void test_read_errors(void)
{
    uint64_t sectors = vdisk_sectors(g_disk);
    uint8_t key, asc;

    /* Beyond the end: failure, with the data phase still completed. */
    uint8_t r10[10] = {0x28};
    put_be32(r10 + 2, (uint32_t)(sectors - 1));
    put_be16(r10 + 7, 2);
    outcome_t o = cmd_in(r10, 10, 2 * SEC);
    CHECK_CYCLE(o, 2 * SEC, 1);
    CHECK_EQ(o.residue, 2 * SEC);
    request_sense(&key, &asc);
    CHECK_EQ(key, 0x05);
    CHECK_EQ(asc, 0x21);
    request_sense(&key, &asc); /* reported once */
    CHECK_EQ(key, 0x00);

    /* The last sector itself is readable. */
    put_be16(r10 + 7, 1);
    check_read(r10, 10, sectors - 1, 1);

    /* The host announces less data than the command implies: phase error. */
    put_be32(r10 + 2, 0);
    put_be16(r10 + 7, 8);
    o = cmd_in(r10, 10, 4 * SEC);
    CHECK_CYCLE(o, 4 * SEC, 2);

    /* The host announces no data at all for a read. */
    o = cmd_none(r10, 10);
    CHECK_CYCLE(o, 0, 2);
}

static void test_writes_are_refused(void)
{
    uint8_t *junk = calloc(1, 128 * 1024);
    uint8_t key, asc;

    /* Full packets only, as every real write is: nothing may be left waiting. */
    uint8_t w10[10] = {0x2A};
    put_be32(w10 + 2, 5000);
    put_be16(w10 + 7, 8);
    outcome_t o = run_cmd(w10, 10, 8 * SEC, false, 0, junk);
    CHECK_CYCLE(o, 0, 1);
    CHECK_EQ(o.residue, 8 * SEC);
    request_sense(&key, &asc);
    CHECK_EQ(key, 0x07);
    CHECK_EQ(asc, 0x27);

    /* Larger than the internal buffer. */
    put_be16(w10 + 7, 256);
    o = run_cmd(w10, 10, 256 * SEC, false, 0, junk);
    CHECK_CYCLE(o, 0, 1);

    /* The disk is untouched. */
    uint8_t r10[10] = {0x28};
    put_be32(r10 + 2, 5000);
    put_be16(r10 + 7, 8);
    check_read(r10, 10, 5000, 8);
    free(junk);
}

static void test_unknown_command_and_sense_lifetime(void)
{
    static const uint8_t odd[6] = {0xEE};
    static const uint8_t tur[6] = {0x00};
    uint8_t key, asc;

    outcome_t o = cmd_none(odd, 6);
    CHECK_CYCLE(o, 0, 1);
    request_sense(&key, &asc);
    CHECK_EQ(key, 0x05);
    CHECK_EQ(asc, 0x20);

    /* With a data-in phase the host still gets its bytes. */
    o = cmd_in(odd, 6, 64);
    CHECK_CYCLE(o, 64, 1);
    CHECK_EQ(o.residue, 64);

    /* A command that succeeds in between discards the old sense data. */
    o = cmd_none(tur, 6);
    CHECK_CYCLE(o, 0, 0);
    request_sense(&key, &asc);
    CHECK_EQ(key, 0x00);
    CHECK_EQ(asc, 0x00);
}

static void test_invalid_command_blocks(void)
{
    uint8_t cbw[31] = {0};
    bot_stats_t before, after;
    bot_get_stats(g_bot, &before);

    /* Wrong signature. */
    mock_reset(&g_mock);
    put_le32(cbw, 0x12345678u);
    cbw[14] = 6;
    mock_queue(&g_mock, cbw, 31);
    CHECK_EQ(bot_run_once(g_bot), 0);
    CHECK_EQ(g_mock.stalls, 1);
    CHECK_EQ(g_mock.in_len, 0);

    /* Wrong length. */
    mock_reset(&g_mock);
    put_le32(cbw, 0x43425355u);
    mock_queue(&g_mock, cbw, 30);
    CHECK_EQ(bot_run_once(g_bot), 0);
    CHECK_EQ(g_mock.stalls, 1);
    CHECK_EQ(g_mock.in_len, 0);

    /* Command length out of range. */
    mock_reset(&g_mock);
    cbw[14] = 17;
    mock_queue(&g_mock, cbw, 31);
    CHECK_EQ(bot_run_once(g_bot), 0);
    CHECK_EQ(g_mock.stalls, 1);

    /* Reserved flag bits. */
    mock_reset(&g_mock);
    cbw[14] = 6;
    cbw[12] = 0x81;
    mock_queue(&g_mock, cbw, 31);
    CHECK_EQ(bot_run_once(g_bot), 0);
    CHECK_EQ(g_mock.stalls, 1);

    bot_get_stats(g_bot, &after);
    CHECK_EQ(after.invalid - before.invalid, 4);
    CHECK_EQ(after.commands, before.commands);

    /* The next valid command works. */
    static const uint8_t tur[6] = {0x00};
    outcome_t o = cmd_none(tur, 6);
    CHECK_CYCLE(o, 0, 0);
}

static void test_transport_failure_and_stats(void)
{
    mock_reset(&g_mock);
    g_mock.fail_recv = ESHUTDOWN;
    CHECK_EQ(bot_run_once(g_bot), -ESHUTDOWN);
    CHECK_EQ(g_mock.in_len, 0);

    bot_stats_t a, b;
    bot_get_stats(g_bot, &a);
    uint8_t r10[10] = {0x28};
    put_be16(r10 + 7, 4);
    outcome_t o = cmd_in(r10, 10, 4 * SEC);
    CHECK_CYCLE(o, 4 * SEC, 0);
    static const uint8_t tur[6] = {0x00};
    o = cmd_none(tur, 6);
    CHECK_CYCLE(o, 0, 0);
    bot_get_stats(g_bot, &b);
    CHECK_EQ(b.commands - a.commands, 2);
    CHECK_EQ(b.reads - a.reads, 1);
    CHECK_EQ(b.read_sectors - a.read_sectors, 4);
    CHECK_EQ(b.last_ops[0], 0x00);
    CHECK_EQ(b.last_ops[1], 0x28);

    bot_reset(g_bot);
    bot_get_stats(g_bot, &a);
    CHECK_EQ(a.resets, b.resets + 1);
}

/*
 * Reply and fill bytes must reach the host as one transfer at every bus
 * speed. Sent as two, the short first one ends the data phase and the host
 * takes the fill bytes for the status (seen with the Linux usb-storage
 * driver: it resets the port).
 */
static void test_data_phase_is_one_transfer(void)
{
    static const unsigned speeds[] = {64, 512, 1024};
    static const uint8_t mode_sense[6] = {0x1A, 0, 0x3F, 0, 192, 0};
    static const uint8_t inquiry[6] = {0x12, 0, 0, 0, 255, 0};
    static const uint8_t unknown[6] = {0xEE};
    uint64_t data = vdisk_first_data_sector(g_disk);

    for (unsigned s = 0; s < 3; s++) {
        g_max_packet = speeds[s];

        outcome_t o = cmd_in(mode_sense, 6, 192);
        CHECK_CYCLE(o, 192, 0);
        CHECK_EQ(o.residue, 192 - 16);

        o = cmd_in(inquiry, 6, 255);
        CHECK_CYCLE(o, 255, 0);
        CHECK_EQ(o.residue, 255 - 36);

        o = cmd_in(unknown, 6, 1000); /* a failed command still fills its data phase */
        CHECK_CYCLE(o, 1000, 1);
        CHECK_EQ(o.residue, 1000);

        /* The host asks for more than the read covers, across several internal chunks. */
        uint8_t r10[10] = {0x28};
        put_be32(r10 + 2, (uint32_t)data);
        put_be16(r10 + 7, 129);
        uint32_t asked = 129 * SEC + 70000;
        o = cmd_in(r10, 10, asked);
        CHECK_CYCLE(o, asked, 0);
        CHECK_EQ(o.residue, 70000);
        int diff = 0;
        for (uint32_t k = 0; o.data_len == asked && k < asked; k++)
            diff += o.data[k] != (k < 129 * SEC ? pattern(k) : 0);
        CHECK_EQ(diff, 0);

        /* An ordinary read, and one with an odd sector count. */
        put_be16(r10 + 7, 300);
        check_read(r10, 10, data, 300);
        put_be16(r10 + 7, 1);
        check_read(r10, 10, data, 1);
    }
    g_max_packet = 512;
}

static void count_hook(void *ctx)
{
    ++*(unsigned *)ctx;
}

/* The hook runs once per command that fetches sectors, and for no other. */
static void test_read_hook(void)
{
    unsigned calls = 0;
    bot_set_read_hook(g_bot, count_hook, &calls);

    uint8_t r10[10] = {0x28};
    put_be16(r10 + 7, 300); /* several internal chunks, one command */
    outcome_t o = cmd_in(r10, 10, 300 * SEC);
    CHECK_CYCLE(o, 300 * SEC, 0);
    CHECK_EQ(calls, 1);

    static const uint8_t tur[6] = {0x00};
    static const uint8_t inq[6] = {0x12, 0, 0, 0, 36, 0};
    cmd_none(tur, 6);
    cmd_in(inq, 6, 36);
    put_be32(r10 + 2, 0xFFFFFFF0u); /* out of range: nothing is fetched */
    cmd_in(r10, 10, 300 * SEC);
    CHECK_EQ(calls, 1);

    bot_set_read_hook(g_bot, NULL, NULL);
}

static void test_trace(void)
{
    char *text = NULL;
    size_t size = 0;
    FILE *f = open_memstream(&text, &size);
    bot_set_trace(g_bot, f);

    uint8_t r10[10] = {0x28};
    put_be32(r10 + 2, 77);
    put_be16(r10 + 7, 2);
    outcome_t o = cmd_in(r10, 10, 2 * SEC);
    CHECK_CYCLE(o, 2 * SEC, 0);
    static const uint8_t tur[6] = {0x00};
    cmd_none(tur, 6);

    bot_set_trace(g_bot, NULL);
    fclose(f);
    CHECK(text && strstr(text, "READ lba=77 n=2") != NULL);
    CHECK(text && strstr(text, "OP 0x00") != NULL);
    free(text);
}

int main(void)
{
    log_set_level(LOG_ERROR);

    static const vdisk_file_t files[] = {{"TEST.264", FILE_SIZE}};
    static const bot_identity_t id = {"TESTVEND", "Test Product", "1.23", "SERIAL123"};
    bot_transport_t tr = {mock_send, mock_recv, mock_stall, &g_mock};

    g_mock.in = malloc(CAPTURE_MAX);
    g_disk = vdisk_new(files, 1, "TEST", 42, read_file, NULL);
    g_bot = bot_new(&tr, g_disk, &id);
    if (!g_disk || !g_bot) {
        fprintf(stderr, "setup failed\n");
        return 1;
    }

    RUN(test_inquiry);
    RUN(test_inquiry_vpd);
    RUN(test_capacity);
    RUN(test_mode_sense_reports_write_protect);
    RUN(test_no_data_commands);
    RUN(test_reads);
    RUN(test_read_errors);
    RUN(test_writes_are_refused);
    RUN(test_unknown_command_and_sense_lifetime);
    RUN(test_invalid_command_blocks);
    RUN(test_transport_failure_and_stats);
    RUN(test_data_phase_is_one_transfer);
    RUN(test_read_hook);
    RUN(test_trace);

    mock_reset(&g_mock);
    bot_free(g_bot);
    vdisk_free(g_disk);
    free(g_mock.in);
    TEST_DONE();
}
