/*
 * Virtual disk: an MBR-partitioned, read-only FAT32 volume that exists only
 * as a function from sector number to bytes. Metadata is computed on demand;
 * file data comes from a callback.
 */
#ifndef NBT_VDISK_H
#define NBT_VDISK_H

#include <stddef.h>
#include <stdint.h>

#define VDISK_SECTOR 512u
#define VDISK_MAX_FILES 8
#define VDISK_NAME_MAX 64

typedef struct {
    char name[VDISK_NAME_MAX]; /* ASCII file name, long names allowed */
    uint64_t size;             /* bytes, below 4 GiB */
} vdisk_file_t;

typedef void (*vdisk_read_file_fn)(void *ctx, unsigned file, uint64_t off, uint8_t *out,
                                   size_t len);

typedef struct vdisk vdisk_t;

/* Returns NULL when the description is invalid (count, sizes, names). */
vdisk_t *vdisk_new(const vdisk_file_t *files, unsigned nfiles, const char *label,
                   uint32_t volume_id, vdisk_read_file_fn read_file, void *ctx);
void vdisk_free(vdisk_t *d);

uint64_t vdisk_sectors(const vdisk_t *d);

/* Sector where the first file's data begins; everything below is metadata or free space. */
uint64_t vdisk_first_data_sector(const vdisk_t *d);

/* Reads count sectors starting at lba. Sectors past the end read as zeros. */
void vdisk_read(vdisk_t *d, uint64_t lba, uint32_t count, uint8_t *out);

#endif
