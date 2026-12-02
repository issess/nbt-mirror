/*
 * Checks the synthesized FAT32 volume from the outside: by reading sectors
 * like a host would and interpreting them with independent code.
 *
 *   test_vdisk                 run the checks
 *   test_vdisk --dump FILE     also write the metadata to a sparse image
 *                              (for fsck.fat and mtools)
 */
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_util.h"
#include "util.h"
#include "vdisk.h"

#define SEC VDISK_SECTOR

static const vdisk_file_t FILES[] = {
    {"MIRROR.h264", 4095ull << 20},
    {"MIRROR.MP4", 4095ull << 20},
    {"small clip.264", 3ull << 20},
};
#define NFILES NBT_ARRAY_LEN(FILES)

/* File content is a function of (file, offset) so any sector can be verified. */
static uint8_t pattern(unsigned file, uint64_t off)
{
    return (uint8_t)((off * 2654435761u >> 13) ^ (off >> 20) ^ (file * 97u));
}

static unsigned g_calls;

static void read_file(void *ctx, unsigned file, uint64_t off, uint8_t *out, size_t len)
{
    (void)ctx;
    g_calls++;
    for (size_t i = 0; i < len; i++)
        out[i] = pattern(file, off + i);
}

typedef struct {
    uint32_t part_start, part_sectors;
    uint32_t reserved, fat_sectors, spc, root_cluster;
    uint64_t data_lba;
    uint32_t clusters;
} geom_t;

static geom_t read_geometry(vdisk_t *d)
{
    uint8_t s[SEC];
    geom_t g = {0};

    vdisk_read(d, 0, 1, s);
    CHECK_EQ(s[510], 0x55);
    CHECK_EQ(s[511], 0xAA);
    CHECK_EQ(s[446 + 4], 0x0C);
    g.part_start = get_le32(s + 446 + 8);
    g.part_sectors = get_le32(s + 446 + 12);
    CHECK_EQ(g.part_start, 2048);
    CHECK_EQ((uint64_t)g.part_start + g.part_sectors, vdisk_sectors(d));

    vdisk_read(d, g.part_start, 1, s);
    CHECK_EQ(s[0], 0xEB);
    CHECK_EQ(get_le16(s + 11), 512);
    g.spc = s[13];
    g.reserved = get_le16(s + 14);
    CHECK_EQ(s[16], 2);
    CHECK_EQ(get_le16(s + 17), 0); /* FAT32: no fixed root directory */
    CHECK_EQ(get_le16(s + 19), 0);
    CHECK_EQ(get_le16(s + 22), 0);
    CHECK_EQ(get_le32(s + 28), g.part_start);
    CHECK_EQ(get_le32(s + 32), g.part_sectors);
    g.fat_sectors = get_le32(s + 36);
    g.root_cluster = get_le32(s + 44);
    CHECK_EQ(get_le16(s + 48), 1);
    CHECK_EQ(get_le16(s + 50), 6);
    CHECK(memcmp(s + 82, "FAT32   ", 8) == 0);
    CHECK_EQ(s[510], 0x55);
    CHECK_EQ(s[511], 0xAA);

    g.data_lba = (uint64_t)g.part_start + g.reserved + 2ull * g.fat_sectors;
    g.clusters = (uint32_t)((g.part_sectors - g.reserved - 2 * g.fat_sectors) / g.spc);
    CHECK(g.clusters >= 65525 + 16); /* unambiguously FAT32 */
    CHECK(g.fat_sectors >= ((uint64_t)g.clusters + 2) * 4 / SEC);
    CHECK_EQ(g.data_lba % g.spc, 0); /* clusters aligned on the disk */

    /* The backup boot sector is identical. */
    uint8_t b[SEC];
    vdisk_read(d, g.part_start + 6, 1, b);
    CHECK(memcmp(s, b, SEC) == 0);
    return g;
}

static uint32_t fat_get(vdisk_t *d, const geom_t *g, unsigned fat, uint32_t cluster)
{
    uint8_t s[SEC];
    uint64_t lba = (uint64_t)g->part_start + g->reserved + (uint64_t)fat * g->fat_sectors +
                   cluster / (SEC / 4);
    vdisk_read(d, lba, 1, s);
    return get_le32(s + (cluster % (SEC / 4)) * 4) & 0x0FFFFFFF;
}

typedef struct {
    char name[256];
    uint32_t cluster, size;
    uint8_t attr;
} dirent_t;

/* Decodes the root directory including long names. Returns the entry count. */
static unsigned read_root(vdisk_t *d, const geom_t *g, dirent_t *out, unsigned max)
{
    uint8_t *dir = malloc((size_t)g->spc * SEC);
    char lfn[256] = "";
    uint8_t lfn_sum = 0;
    unsigned count = 0;

    vdisk_read(d, g->data_lba + (uint64_t)(g->root_cluster - 2) * g->spc, g->spc, dir);
    for (unsigned i = 0; i < g->spc * SEC / 32 && count < max; i++) {
        const uint8_t *e = dir + i * 32;
        if (e[0] == 0)
            break;
        if (e[11] == 0x0F) {
            static const uint8_t pos[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
            unsigned ord = e[0] & 0x3F;
            if (e[0] & 0x40)
                memset(lfn, 0, sizeof(lfn));
            for (unsigned k = 0; k < 13; k++) {
                uint16_t ch = get_le16(e + pos[k]);
                if (ch != 0 && ch != 0xFFFF)
                    lfn[(ord - 1) * 13 + k] = (char)ch;
            }
            lfn_sum = e[13];
            continue;
        }
        dirent_t *o = &out[count++];
        o->attr = e[11];
        o->cluster = ((uint32_t)get_le16(e + 20) << 16) | get_le16(e + 26);
        o->size = get_le32(e + 28);
        if (lfn[0]) {
            uint8_t sum = 0;
            for (int k = 0; k < 11; k++)
                sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + e[k]);
            CHECK_EQ(sum, lfn_sum); /* long name belongs to this short entry */
            snprintf(o->name, sizeof(o->name), "%s", lfn);
        } else {
            int n = 0;
            for (int k = 0; k < 8 && e[k] != ' '; k++)
                o->name[n++] = (char)e[k];
            if (e[8] != ' ')
                o->name[n++] = '.';
            for (int k = 8; k < 11 && e[k] != ' '; k++)
                o->name[n++] = (char)e[k];
            o->name[n] = '\0';
        }
        lfn[0] = '\0';
    }
    free(dir);
    return count;
}

static void test_layout_and_files(void)
{
    vdisk_t *d = vdisk_new(FILES, NFILES, "MIRROR", 0x1234ABCD, read_file, NULL);
    CHECK(d != NULL);
    if (!d)
        return;
    geom_t g = read_geometry(d);

    /* FSInfo. */
    uint8_t s[SEC];
    vdisk_read(d, g.part_start + 1, 1, s);
    CHECK_EQ(get_le32(s), 0x41615252);
    CHECK_EQ(get_le32(s + 484), 0x61417272);
    CHECK_EQ(get_le32(s + 508), 0xAA550000);
    uint32_t free_claimed = get_le32(s + 488);

    /* Reserved FAT entries and the root directory chain. */
    CHECK_EQ(fat_get(d, &g, 0, 0), 0x0FFFFFF8);
    CHECK_EQ(fat_get(d, &g, 0, 1), 0x0FFFFFFF);
    CHECK_EQ(fat_get(d, &g, 0, g.root_cluster), 0x0FFFFFFF);

    dirent_t ents[16];
    unsigned n = read_root(d, &g, ents, 16);
    CHECK_EQ(n, NFILES + 1);
    CHECK_EQ(ents[0].attr, 0x08); /* volume label first */
    CHECK(strcmp(ents[0].name, "MIRROR") == 0);

    uint64_t used = 1; /* root directory */
    uint32_t prev_end = g.root_cluster + 1;
    for (unsigned i = 0; i < NFILES && i + 1 < n; i++) {
        const dirent_t *e = &ents[i + 1];
        CHECK(strcmp(e->name, FILES[i].name) == 0);
        CHECK_EQ(e->size, FILES[i].size);
        CHECK(e->attr & 0x01); /* read-only */
        CHECK(e->cluster >= prev_end);

        /* Walk the whole chain in both FAT copies. */
        uint32_t want = (uint32_t)((FILES[i].size + g.spc * SEC - 1) / (g.spc * SEC));
        uint32_t c = e->cluster, len = 0;
        int bad = 0;
        while (c < 0x0FFFFFF8 && len <= want) {
            uint32_t next = fat_get(d, &g, 0, c);
            len++;
            if (next < 0x0FFFFFF8 && next != c + 1)
                bad++; /* files are single contiguous runs */
            /* Checking the second copy on every entry would double the run time. */
            if ((len & 0x3FF) == 1 && fat_get(d, &g, 1, c) != next)
                bad++;
            c = next;
        }
        CHECK_EQ(bad, 0);
        CHECK_EQ(len, want);
        used += want;
        prev_end = e->cluster + want;

        /* Content: first sector, a sector deep inside, the last sector. */
        uint64_t first_lba = g.data_lba + (uint64_t)(e->cluster - 2) * g.spc;
        uint64_t sectors = FILES[i].size / SEC;
        uint64_t probes[] = {0, sectors / 3, sectors - 1};
        for (unsigned p = 0; p < 3; p++) {
            vdisk_read(d, first_lba + probes[p], 1, s);
            int diff = 0;
            for (unsigned k = 0; k < SEC; k++)
                diff += s[k] != pattern(i, probes[p] * SEC + k);
            CHECK_EQ(diff, 0);
        }
    }
    CHECK(prev_end <= g.clusters + 2);
    CHECK_EQ(free_claimed, g.clusters - used);

    /* Free space around the files reads as zeros and has free FAT entries. */
    CHECK_EQ(fat_get(d, &g, 0, g.root_cluster + 1), 0);
    CHECK_EQ(fat_get(d, &g, 0, g.clusters + 1), 0);
    vdisk_read(d, g.data_lba + g.spc, 1, s);
    int nonzero = 0;
    for (unsigned k = 0; k < SEC; k++)
        nonzero += s[k] != 0;
    CHECK_EQ(nonzero, 0);

    CHECK_EQ(vdisk_first_data_sector(d), g.data_lba + (uint64_t)(ents[1].cluster - 2) * g.spc);
    vdisk_free(d);
}

/* Reads that span regions must equal the same sectors read one at a time. */
static void test_spanning_reads(void)
{
    vdisk_t *d = vdisk_new(FILES, NFILES, "MIRROR", 1, read_file, NULL);
    geom_t g = read_geometry(d);
    dirent_t ents[16];
    read_root(d, &g, ents, 16);

    uint64_t file0 = g.data_lba + (uint64_t)(ents[1].cluster - 2) * g.spc;
    uint64_t file1 = g.data_lba + (uint64_t)(ents[2].cluster - 2) * g.spc;
    uint64_t starts[] = {
        0,                      /* MBR into the gap before the partition */
        g.part_start - 2,       /* gap into boot sector and FSInfo */
        g.data_lba - 3,         /* end of FAT 2 into the root directory */
        file0 - 4,              /* free space into file 0 */
        file1 - 5,              /* file 0 into file 1 */
        vdisk_sectors(d) - 3,   /* past the end of the disk */
    };
    enum { N = 16 };
    uint8_t big[N * SEC], one[SEC];

    for (unsigned i = 0; i < NBT_ARRAY_LEN(starts); i++) {
        vdisk_read(d, starts[i], N, big);
        int diff = 0;
        for (unsigned k = 0; k < N; k++) {
            vdisk_read(d, starts[i] + k, 1, one);
            diff += memcmp(big + k * SEC, one, SEC) != 0;
        }
        CHECK_EQ(diff, 0);
    }

    /* A long read inside one file is a single callback. */
    g_calls = 0;
    vdisk_read(d, file0 + 100, N, big);
    CHECK_EQ(g_calls, 1);
    vdisk_free(d);
}

static void test_rejects_bad_input(void)
{
    vdisk_file_t f = {"OK.264", 1 << 20};
    CHECK(vdisk_new(&f, 0, "X", 1, read_file, NULL) == NULL);
    CHECK(vdisk_new(&f, 1, "X", 1, NULL, NULL) == NULL);

    vdisk_file_t zero = {"A.264", 0};
    CHECK(vdisk_new(&zero, 1, "X", 1, read_file, NULL) == NULL);
    vdisk_file_t huge = {"A.264", 1ull << 32};
    CHECK(vdisk_new(&huge, 1, "X", 1, read_file, NULL) == NULL);
    vdisk_file_t slash = {"a/b.264", 1 << 20};
    CHECK(vdisk_new(&slash, 1, "X", 1, read_file, NULL) == NULL);
    vdisk_file_t empty = {"", 1 << 20};
    CHECK(vdisk_new(&empty, 1, "X", 1, read_file, NULL) == NULL);

    /* A tiny file still yields a volume large enough to be FAT32. */
    vdisk_t *d = vdisk_new(&f, 1, NULL, 1, read_file, NULL);
    CHECK(d != NULL);
    if (d) {
        geom_t g = read_geometry(d);
        CHECK(g.clusters >= 65525 + 16);
        vdisk_free(d);
    }
}

/* Writes everything below the first file's data; the rest stays a hole. */
static int dump_image(const char *path)
{
    vdisk_t *d = vdisk_new(FILES, NFILES, "MIRROR", 0x1234ABCD, read_file, NULL);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (!d || fd < 0)
        return 1;
    uint8_t buf[64 * SEC];
    uint64_t meta = vdisk_first_data_sector(d);
    for (uint64_t lba = 0; lba < meta; lba += 64) {
        uint32_t n = (uint32_t)NBT_MIN((uint64_t)64, meta - lba);
        vdisk_read(d, lba, n, buf);
        if (pwrite(fd, buf, (size_t)n * SEC, (off_t)(lba * SEC)) < 0)
            return 1;
    }
    if (ftruncate(fd, (off_t)(vdisk_sectors(d) * SEC)) < 0)
        return 1;
    close(fd);
    vdisk_free(d);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--dump") == 0)
        return dump_image(argv[2]);

    RUN(test_layout_and_files);
    RUN(test_spanning_reads);
    RUN(test_rejects_bad_input);
    TEST_DONE();
}
