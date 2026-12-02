/* Minimal H.264 Annex-B helpers: NAL scanning and stream padding. */
#ifndef NBT_H264_H
#define NBT_H264_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    H264_NAL_SLICE = 1,
    H264_NAL_IDR = 5,
    H264_NAL_SEI = 6,
    H264_NAL_SPS = 7,
    H264_NAL_PPS = 8,
    H264_NAL_AUD = 9,
    H264_NAL_FILLER = 12,
};

enum { H264_PAD_FILLER = 0, H264_PAD_ZEROS = 1 };

typedef struct {
    size_t start;   /* offset of the start code (including a leading zero_byte) */
    size_t payload; /* offset of the NAL header byte */
    size_t end;     /* offset one past the last payload byte (trailing zeros trimmed) */
    uint8_t type;   /* nal_unit_type */
} h264_nal_t;

/*
 * Finds the next NAL unit at or after *pos. Returns false when there is none.
 * On success *pos is advanced so the next call continues after this unit.
 */
bool h264_next_nal(const uint8_t *buf, size_t len, size_t *pos, h264_nal_t *nal);

/* Access unit delimiter that allows any slice type. */
#define H264_AUD_LEN 6
extern const uint8_t h264_aud[H264_AUD_LEN];

/*
 * Writes exactly n bytes that a decoder skips: filler NAL units (or zero
 * bytes when mode is H264_PAD_ZEROS or n is too small for a filler unit).
 * Must only be placed between complete NAL units.
 */
void h264_write_padding(uint8_t *dst, size_t n, int mode);

#endif
