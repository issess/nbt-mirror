#include "vdisk.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

/*
 * Layout (sectors):
 *   0                       MBR, one partition of type 0x0C
 *   PART_START              FAT32 volume
 *     +0, +6                boot sector and its backup
 *     +1, +7                FSInfo and its backup
 *     +reserved             FAT 1, FAT 2
 *     +data                 cluster 2 = root directory
 *                           GAP_CLUSTERS of free space
 *                           file 0, file 1, ... each one contiguous cluster run
 *                           GAP_CLUSTERS of free space
 *
 * The free space around the files absorbs hosts that probe the start and the
 * end of a disk for other signatures.
 */
#define PART_START 2048u
#define SPC 64u                         /* sectors per cluster: 32 KiB */
#define CLUSTER_BYTES (SPC * VDISK_SECTOR)
#define RESERVED_MIN 32u
#define NUM_FATS 2u
#define ROOT_CLUSTER 2u
#define GAP_CLUSTERS 128u               /* 4 MiB */
#define MIN_CLUSTERS 65600u             /* FAT32 needs 65525; stay clear of the edge */
#define FAT_EOC 0x0FFFFFFFu
#define ENTRIES_PER_FAT_SECTOR (VDISK_SECTOR / 4u)

#define ATTR_READ_ONLY 0x01
#define ATTR_VOLUME_ID 0x08
#define ATTR_ARCHIVE 0x20
#define ATTR_LFN 0x0F

/* 2026-12-01 12:00:00 in FAT encoding. */
#define FAT_DATE ((uint16_t)(((2026 - 1980) << 9) | (12 << 5) | 1))
#define FAT_TIME ((uint16_t)(12 << 11))

typedef struct {
    uint64_t size;
    uint32_t first_cluster;
    uint32_t clusters;
} vfile_t;

struct vdisk {
    vfile_t files[VDISK_MAX_FILES];
    unsigned nfiles;

    uint32_t clusters;     /* data clusters in the volume */
    uint32_t fat_sectors;  /* per FAT */
    uint32_t reserved;     /* reserved sectors, including the boot sector */
    uint32_t part_sectors;
    uint64_t data_lba;     /* disk sector of cluster 2 */
    uint64_t total_sectors;
    uint32_t free_clusters;
    uint32_t volume_id;
    char label[11];

    uint8_t root[CLUSTER_BYTES];
    vdisk_read_file_fn read_file;
    void *ctx;
};

/* ---- directory ----------------------------------------------------------- */

static bool sfn_char_ok(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("!#$%&'()-@^_`{}~", c);
}

static uint8_t sfn_checksum(const uint8_t sfn[11])
{
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + sfn[i]);
    return sum;
}

/*
 * Builds the 11-byte short name for `name`. Sets *exact when the short name
 * alone represents the name (no long-name entries needed).
 */
static void make_sfn(const char *name, unsigned ordinal, uint8_t sfn[11], bool *exact)
{
    const char *dot = strrchr(name, '.');
    size_t base_len = dot && dot != name ? (size_t)(dot - name) : strlen(name);
    const char *ext = dot && dot != name ? dot + 1 : "";
    size_t ext_len = strlen(ext);

    *exact = base_len >= 1 && base_len <= 8 && ext_len <= 3;
    for (size_t i = 0; *exact && i < base_len; i++)
        if (!sfn_char_ok(name[i]))
            *exact = false;
    for (size_t i = 0; *exact && i < ext_len; i++)
        if (!sfn_char_ok(ext[i]))
            *exact = false;

    memset(sfn, ' ', 11);
    if (*exact) {
        memcpy(sfn, name, base_len);
        memcpy(sfn + 8, ext, ext_len);
        return;
    }

    /* Lossy alias: up to six valid characters, then ~N. */
    size_t n = 0;
    for (size_t i = 0; i < base_len && n < 6; i++) {
        char c = (char)toupper((unsigned char)name[i]);
        if (sfn_char_ok(c))
            sfn[n++] = (uint8_t)c;
    }
    if (n == 0)
        sfn[n++] = '_';
    sfn[n++] = '~';
    sfn[n] = (uint8_t)('1' + ordinal % 9);
    n = 0;
    for (size_t i = 0; i < ext_len && n < 3; i++) {
        char c = (char)toupper((unsigned char)ext[i]);
        if (sfn_char_ok(c))
            sfn[8 + n++] = (uint8_t)c;
    }
}

static uint8_t *put_lfn_entries(uint8_t *p, const char *name, uint8_t checksum)
{
    static const uint8_t char_pos[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    size_t len = strlen(name);
    unsigned parts = (unsigned)((len + 12) / 13);

    for (unsigned part = parts; part >= 1; part--) {
        memset(p, 0, 32);
        p[0] = (uint8_t)(part | (part == parts ? 0x40 : 0));
        p[11] = ATTR_LFN;
        p[13] = checksum;
        for (unsigned i = 0; i < 13; i++) {
            size_t ci = (size_t)(part - 1) * 13 + i;
            uint16_t ch = ci < len ? (uint8_t)name[ci] : (ci == len ? 0x0000 : 0xFFFF);
            put_le16(p + char_pos[i], ch);
        }
        p += 32;
    }
    return p;
}

static uint8_t *put_sfn_entry(uint8_t *p, const uint8_t sfn[11], uint8_t attr, uint32_t cluster,
                              uint32_t size)
{
    memset(p, 0, 32);
    memcpy(p, sfn, 11);
    p[11] = attr;
    put_le16(p + 14, FAT_TIME);
    put_le16(p + 16, FAT_DATE);
    put_le16(p + 18, FAT_DATE);
    put_le16(p + 20, (uint16_t)(cluster >> 16));
    put_le16(p + 22, FAT_TIME);
    put_le16(p + 24, FAT_DATE);
    put_le16(p + 26, (uint16_t)cluster);
    put_le32(p + 28, size);
    return p + 32;
}

static bool name_ok(const char *name)
{
    size_t len = strlen(name);
    if (len == 0 || len >= VDISK_NAME_MAX || name[0] == '.' || name[0] == ' ')
        return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c > 0x7E || strchr("\"*/:<>?\\|", c))
            return false;
    }
    return true;
}

static void build_root(vdisk_t *d, const vdisk_file_t *files)
{
    uint8_t *p = d->root;
    uint8_t sfn[11];

    memcpy(sfn, d->label, 11);
    p = put_sfn_entry(p, sfn, ATTR_VOLUME_ID, 0, 0);

    for (unsigned i = 0; i < d->nfiles; i++) {
        bool exact;
        make_sfn(files[i].name, i, sfn, &exact);
        if (!exact)
            p = put_lfn_entries(p, files[i].name, sfn_checksum(sfn));
        p = put_sfn_entry(p, sfn, ATTR_ARCHIVE | ATTR_READ_ONLY, d->files[i].first_cluster,
                          (uint32_t)d->files[i].size);
    }
}

/* ---- metadata sectors ---------------------------------------------------- */

static void gen_mbr(const vdisk_t *d, uint8_t *s)
{
    memset(s, 0, VDISK_SECTOR);
    put_le32(s + 440, d->volume_id);
    uint8_t *e = s + 446;
    e[0] = 0x00; /* not bootable */
    e[1] = 0x20; /* CHS of sector 2048 with 255 heads, 63 sectors */
    e[2] = 0x21;
    e[3] = 0x00;
    e[4] = 0x0C; /* FAT32 with LBA addressing */
    e[5] = 0xFE; /* CHS end: beyond what CHS can express */
    e[6] = 0xFF;
    e[7] = 0xFF;
    put_le32(e + 8, PART_START);
    put_le32(e + 12, d->part_sectors);
    s[510] = 0x55;
    s[511] = 0xAA;
}

static void gen_boot(const vdisk_t *d, uint8_t *s)
{
    memset(s, 0, VDISK_SECTOR);
    s[0] = 0xEB;
    s[1] = 0x58;
    s[2] = 0x90;
    memcpy(s + 3, "MSWIN4.1", 8);
    put_le16(s + 11, VDISK_SECTOR);
    s[13] = SPC;
    put_le16(s + 14, (uint16_t)d->reserved);
    s[16] = NUM_FATS;
    s[21] = 0xF8;
    put_le16(s + 24, 63);
    put_le16(s + 26, 255);
    put_le32(s + 28, PART_START);
    put_le32(s + 32, d->part_sectors);
    put_le32(s + 36, d->fat_sectors);
    put_le32(s + 44, ROOT_CLUSTER);
    put_le16(s + 48, 1); /* FSInfo sector */
    put_le16(s + 50, 6); /* backup boot sector */
    s[64] = 0x80;
    s[66] = 0x29;
    put_le32(s + 67, d->volume_id);
    memcpy(s + 71, d->label, 11);
    memcpy(s + 82, "FAT32   ", 8);
    s[510] = 0x55;
    s[511] = 0xAA;
}

static void gen_fsinfo(const vdisk_t *d, uint8_t *s)
{
    memset(s, 0, VDISK_SECTOR);
    put_le32(s, 0x41615252);
    put_le32(s + 484, 0x61417272);
    put_le32(s + 488, d->free_clusters);
    put_le32(s + 492, 0xFFFFFFFF);
    put_le32(s + 508, 0xAA550000);
}

static uint32_t fat_entry(const vdisk_t *d, uint32_t e)
{
    if (e == 0)
        return 0x0FFFFFF8;
    if (e == 1 || e == ROOT_CLUSTER)
        return FAT_EOC;
    for (unsigned i = 0; i < d->nfiles; i++) {
        const vfile_t *f = &d->files[i];
        if (e >= f->first_cluster && e < f->first_cluster + f->clusters)
            return e + 1 == f->first_cluster + f->clusters ? FAT_EOC : e + 1;
    }
    return 0;
}

static void gen_fat(const vdisk_t *d, uint32_t fat_sector, uint8_t *s)
{
    uint32_t first = fat_sector * ENTRIES_PER_FAT_SECTOR;
    for (uint32_t i = 0; i < ENTRIES_PER_FAT_SECTOR; i++) {
        uint32_t e = first + i;
        put_le32(s + i * 4, e < d->clusters + 2 ? fat_entry(d, e) : 0);
    }
}

/* ---- public API ---------------------------------------------------------- */

vdisk_t *vdisk_new(const vdisk_file_t *files, unsigned nfiles, const char *label,
                   uint32_t volume_id, vdisk_read_file_fn read_file, void *ctx)
{
    if (nfiles == 0 || nfiles > VDISK_MAX_FILES || !read_file)
        return NULL;

    vdisk_t *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    d->nfiles = nfiles;
    d->volume_id = volume_id;
    d->read_file = read_file;
    d->ctx = ctx;

    memset(d->label, ' ', sizeof(d->label));
    for (size_t i = 0; label && label[i] && i < sizeof(d->label); i++) {
        char c = (char)toupper((unsigned char)label[i]);
        d->label[i] = sfn_char_ok(c) || c == ' ' ? c : '_';
    }

    uint64_t next = ROOT_CLUSTER + 1 + GAP_CLUSTERS;
    for (unsigned i = 0; i < nfiles; i++) {
        if (files[i].size == 0 || files[i].size > 0xFFFFFFFFull || !name_ok(files[i].name)) {
            free(d);
            return NULL;
        }
        d->files[i].size = files[i].size;
        d->files[i].first_cluster = (uint32_t)next;
        d->files[i].clusters = (uint32_t)((files[i].size + CLUSTER_BYTES - 1) / CLUSTER_BYTES);
        next += d->files[i].clusters;
    }
    next += GAP_CLUSTERS;

    uint64_t clusters = NBT_MAX(next - 2, (uint64_t)MIN_CLUSTERS);
    d->clusters = (uint32_t)clusters;
    d->fat_sectors =
        (uint32_t)(((clusters + 2) * 4 + VDISK_SECTOR - 1) / VDISK_SECTOR);
    d->reserved = RESERVED_MIN;
    while ((PART_START + d->reserved + NUM_FATS * d->fat_sectors) % SPC != 0)
        d->reserved++; /* keep clusters aligned to 32 KiB on the disk */
    d->part_sectors = (uint32_t)(d->reserved + NUM_FATS * d->fat_sectors + clusters * SPC);
    d->data_lba = (uint64_t)PART_START + d->reserved + NUM_FATS * d->fat_sectors;
    d->total_sectors = (uint64_t)PART_START + d->part_sectors;

    uint64_t used = 1;
    for (unsigned i = 0; i < nfiles; i++)
        used += d->files[i].clusters;
    d->free_clusters = (uint32_t)(clusters - used);

    build_root(d, files);
    return d;
}

void vdisk_free(vdisk_t *d)
{
    free(d);
}

uint64_t vdisk_sectors(const vdisk_t *d)
{
    return d->total_sectors;
}

uint64_t vdisk_first_data_sector(const vdisk_t *d)
{
    return d->data_lba + (uint64_t)(d->files[0].first_cluster - 2) * SPC;
}

// @MX:ANCHOR: [AUTO] Every byte the USB host sees comes through here.
// @MX:REASON: SCSI READ, the NBD test server and the image dump all depend on the layout computed
//             in vdisk_new staying in step with gen_boot/gen_fat/build_root.
void vdisk_read(vdisk_t *d, uint64_t lba, uint32_t count, uint8_t *out)
{
    while (count > 0) {
        if (lba >= d->total_sectors) {
            memset(out, 0, (size_t)count * VDISK_SECTOR);
            return;
        }

        if (lba >= d->data_lba) {
            uint64_t rel = lba - d->data_lba;
            uint32_t cluster = (uint32_t)(rel / SPC) + 2;
            uint32_t sec_in_cluster = (uint32_t)(rel % SPC);

            const vfile_t *f = NULL;
            unsigned fi = 0;
            for (; fi < d->nfiles; fi++) {
                const vfile_t *c = &d->files[fi];
                if (cluster >= c->first_cluster && cluster < c->first_cluster + c->clusters) {
                    f = c;
                    break;
                }
            }
            if (f) {
                /* One callback for the whole stretch inside this file. */
                uint64_t file_sector = (uint64_t)(cluster - f->first_cluster) * SPC + sec_in_cluster;
                uint64_t left = (uint64_t)f->clusters * SPC - file_sector;
                uint32_t n = (uint32_t)NBT_MIN((uint64_t)count, left);
                d->read_file(d->ctx, fi, file_sector * VDISK_SECTOR, out,
                             (size_t)n * VDISK_SECTOR);
                out += (size_t)n * VDISK_SECTOR;
                lba += n;
                count -= n;
                continue;
            }
            if (cluster == ROOT_CLUSTER)
                memcpy(out, d->root + (size_t)sec_in_cluster * VDISK_SECTOR, VDISK_SECTOR);
            else
                memset(out, 0, VDISK_SECTOR);
        } else if (lba == 0) {
            gen_mbr(d, out);
        } else if (lba < PART_START) {
            memset(out, 0, VDISK_SECTOR);
        } else {
            uint32_t p = (uint32_t)(lba - PART_START);
            if (p == 0 || p == 6) {
                gen_boot(d, out);
            } else if (p == 1 || p == 7) {
                gen_fsinfo(d, out);
            } else if (p == 2 || p == 8) {
                memset(out, 0, VDISK_SECTOR);
                out[510] = 0x55;
                out[511] = 0xAA;
            } else if (p < d->reserved) {
                memset(out, 0, VDISK_SECTOR);
            } else {
                gen_fat(d, (p - d->reserved) % d->fat_sectors, out);
            }
        }
        out += VDISK_SECTOR;
        lba++;
        count--;
    }
}
