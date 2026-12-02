#include "h264.h"

#include <string.h>

#include "util.h"

const uint8_t h264_aud[H264_AUD_LEN] = {0x00, 0x00, 0x00, 0x01, 0x09, 0xF0};

/* Returns the offset of the next 00 00 01 at or after from, or len. */
static size_t find_start_code(const uint8_t *buf, size_t len, size_t from)
{
    for (size_t i = from; i + 3 <= len; i++) {
        if (buf[i + 2] > 1) {
            i += 2; /* neither this byte nor the next two can start a code */
            continue;
        }
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)
            return i;
    }
    return len;
}

bool h264_next_nal(const uint8_t *buf, size_t len, size_t *pos, h264_nal_t *nal)
{
    size_t sc = find_start_code(buf, len, *pos);
    if (sc + 3 >= len)
        return false;

    size_t payload = sc + 3;
    size_t next = find_start_code(buf, len, payload);
    size_t end = next;
    /* Zero bytes before the next start code belong to that start code. */
    while (end > payload + 1 && buf[end - 1] == 0)
        end--;

    nal->start = (sc > 0 && buf[sc - 1] == 0) ? sc - 1 : sc;
    nal->payload = payload;
    nal->end = end;
    nal->type = buf[payload] & 0x1F;
    *pos = next;
    return true;
}

/* Smallest filler unit: start code, header, rbsp trailing bits. */
#define FILLER_MIN 6
#define FILLER_MAX 2048

void h264_write_padding(uint8_t *dst, size_t n, int mode)
{
    if (mode == H264_PAD_ZEROS) {
        memset(dst, 0, n);
        return;
    }
    while (n > 0) {
        if (n < FILLER_MIN) {
            /* Extra zero bytes extend the next start code prefix. */
            memset(dst, 0, n);
            return;
        }
        size_t unit = NBT_MIN(n, (size_t)FILLER_MAX);
        if (n - unit > 0 && n - unit < FILLER_MIN)
            unit = n - FILLER_MIN; /* leave room for a last valid unit */
        dst[0] = 0x00;
        dst[1] = 0x00;
        dst[2] = 0x00;
        dst[3] = 0x01;
        dst[4] = H264_NAL_FILLER;
        memset(dst + 5, 0xFF, unit - FILLER_MIN);
        dst[unit - 1] = 0x80;
        dst += unit;
        n -= unit;
    }
}
