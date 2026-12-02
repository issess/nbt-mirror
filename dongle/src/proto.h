/*
 * Wire protocol between the phone app and the dongle (TCP, little endian).
 *
 * Phone -> dongle:
 *   hello:   "NBT1", u32 length, then `length` bytes of "key=value\n" text
 *   message: u8 type, u8 flags, u16 reserved, u32 length, u64 pts_us, payload
 *
 * Dongle -> phone:
 *   message: u8 type, u8[3] reserved, u32 length, payload
 *
 * A UDP beacon ("NBTMIRROR1 port=<tcp port> name=<host name>") is broadcast on
 * PROTO_BEACON_PORT once a second so the app can find the dongle.
 */
#ifndef NBT_PROTO_H
#define NBT_PROTO_H

#define PROTO_MAGIC "NBT1"
#define PROTO_DEFAULT_PORT 47800
#define PROTO_BEACON_PORT 47801
#define PROTO_BEACON_PREFIX "NBTMIRROR1"

#define PROTO_HELLO_MAX 4096u
#define PROTO_PAYLOAD_MAX (4u << 20)
#define PROTO_CLIENT_HDR 16u
#define PROTO_SERVER_HDR 8u

/* Phone -> dongle message types. */
enum {
    PROTO_C_VIDEO = 1,   /* one H.264 access unit, Annex-B */
    PROTO_C_PING = 2,    /* keep-alive, no payload */
    PROTO_C_CONTROL = 3, /* "key=value\n" text: tuning values, drain_ms */
};

/* Flags of PROTO_C_VIDEO. Informational; the dongle inspects the NAL units itself. */
enum {
    PROTO_F_KEY = 1,
    PROTO_F_CONFIG = 2,
};

/* Dongle -> phone message types. */
enum {
    PROTO_S_KEY_REQUEST = 0x81, /* please produce a key frame now */
    PROTO_S_STATUS = 0x82,      /* "key=value\n" text */
    PROTO_S_LOG = 0x83,         /* one log line */
};

#endif
