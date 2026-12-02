#include <stdlib.h>
#include <string.h>

#include "h264.h"
#include "test_util.h"

static void test_scan_start_codes(void)
{
    /* 4-byte code, 3-byte code, trailing zeros before the next code, last unit to the end. */
    static const uint8_t buf[] = {0, 0, 0, 1, 0x67, 0xAA, 0xBB, 0, 0, 1, 0x68, 0xCC, 0,
                                  0, 0, 0, 1, 0x65, 0x88, 0x11, 0x22};
    size_t pos = 0;
    h264_nal_t n;

    CHECK(h264_next_nal(buf, sizeof(buf), &pos, &n));
    CHECK_EQ(n.type, H264_NAL_SPS);
    CHECK_EQ(n.start, 0);
    CHECK_EQ(n.payload, 4);
    CHECK_EQ(n.end, 7);

    CHECK(h264_next_nal(buf, sizeof(buf), &pos, &n));
    CHECK_EQ(n.type, H264_NAL_PPS);
    CHECK_EQ(n.start, 7);
    CHECK_EQ(n.payload, 10);
    CHECK_EQ(n.end, 12); /* the zeros belong to the next start code */

    CHECK(h264_next_nal(buf, sizeof(buf), &pos, &n));
    CHECK_EQ(n.type, H264_NAL_IDR);
    CHECK_EQ(n.payload, 17);
    CHECK_EQ(n.end, sizeof(buf));

    CHECK(!h264_next_nal(buf, sizeof(buf), &pos, &n));
}

static void test_scan_edge_cases(void)
{
    static const uint8_t none[] = {1, 2, 3, 0, 0, 2, 0, 0};
    static const uint8_t bare_code[] = {0, 0, 1};
    size_t pos = 0;
    h264_nal_t n;

    CHECK(!h264_next_nal(none, sizeof(none), &pos, &n));
    pos = 0;
    CHECK(!h264_next_nal(bare_code, sizeof(bare_code), &pos, &n));
    pos = 0;
    CHECK(!h264_next_nal(none, 0, &pos, &n));
}

/* Padding of every length must parse as nothing but filler units. */
static void test_padding_is_skippable(void)
{
    enum { MAX = 5000, TAIL = 8 };
    uint8_t *buf = malloc(MAX + TAIL);

    for (size_t len = 0; len <= MAX; len++) {
        /* Follow the padding with a real unit, as in the stream. */
        static const uint8_t next[TAIL] = {0, 0, 0, 1, 0x41, 0x9A, 0x55, 0x80};
        memset(buf, 0x5A, len);
        h264_write_padding(buf, len, H264_PAD_FILLER);
        memcpy(buf + len, next, TAIL);

        size_t pos = 0;
        h264_nal_t n;
        size_t fillers = 0, slices = 0, other = 0;
        while (h264_next_nal(buf, len + TAIL, &pos, &n)) {
            if (n.type == H264_NAL_FILLER) {
                fillers++;
                if (buf[n.end - 1] != 0x80)
                    other++; /* must end with the stop bit */
                for (size_t i = n.payload + 1; i + 1 < n.end; i++)
                    if (buf[i] != 0xFF)
                        other++;
            } else if (n.type == H264_NAL_SLICE && n.payload == len + 4) {
                slices++;
            } else {
                other++;
            }
        }
        if (other != 0 || slices != 1 || (len >= 6 && fillers == 0)) {
            CHECK(other == 0);
            CHECK_EQ(slices, 1);
            fprintf(stderr, "  at padding length %zu\n", len);
            break;
        }
    }
    g_checks++;
    free(buf);
}

static void test_padding_zeros(void)
{
    uint8_t buf[64];
    memset(buf, 0xEE, sizeof(buf));
    h264_write_padding(buf, 40, H264_PAD_ZEROS);
    int nonzero = 0;
    for (int i = 0; i < 40; i++)
        nonzero += buf[i] != 0;
    CHECK_EQ(nonzero, 0);
    CHECK_EQ(buf[40], 0xEE); /* nothing written past the end */
}

static void test_aud(void)
{
    size_t pos = 0;
    h264_nal_t n;
    CHECK(h264_next_nal(h264_aud, H264_AUD_LEN, &pos, &n));
    CHECK_EQ(n.type, H264_NAL_AUD);
}

int main(void)
{
    RUN(test_scan_start_codes);
    RUN(test_scan_edge_cases);
    RUN(test_padding_is_skippable);
    RUN(test_padding_zeros);
    RUN(test_aud);
    TEST_DONE();
}
