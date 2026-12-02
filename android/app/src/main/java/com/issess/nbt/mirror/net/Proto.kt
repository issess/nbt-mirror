package com.issess.nbt.mirror.net

/**
 * Wire protocol between this app and the dongle. Mirrors dongle/src/proto.h;
 * all integers are little endian.
 *
 * Phone -> dongle: hello = "NBT1", u32 length, "key=value\n" text; then
 * messages of u8 type, u8 flags, u16 reserved, u32 length, u64 pts_us, payload.
 * Dongle -> phone: messages of u8 type, 3 reserved bytes, u32 length, payload.
 */
object Proto {
    const val DEFAULT_PORT = 47800
    const val BEACON_PORT = 47801
    const val BEACON_PREFIX = "NBTMIRROR1"

    const val C_VIDEO = 1
    const val C_PING = 2
    const val C_CONTROL = 3

    const val FLAG_KEY = 1
    const val FLAG_CONFIG = 2

    const val S_KEY_REQUEST = 0x81
    const val S_STATUS = 0x82
    const val S_LOG = 0x83

    const val CLIENT_HEADER = 16
    const val SERVER_HEADER = 8

    /** The dongle rejects larger hello and control texts. */
    const val TEXT_MAX = 4096

    /** The dongle rejects larger payloads. */
    const val PAYLOAD_MAX = 4 shl 20

    /** Sanity limit for what the dongle sends us (status and log text). */
    const val SERVER_PAYLOAD_MAX = 64 * 1024

    private val MAGIC = byteArrayOf('N'.code.toByte(), 'B'.code.toByte(), 'T'.code.toByte(), '1'.code.toByte())

    fun putLe32(dst: ByteArray, off: Int, v: Int) {
        dst[off] = v.toByte()
        dst[off + 1] = (v ushr 8).toByte()
        dst[off + 2] = (v ushr 16).toByte()
        dst[off + 3] = (v ushr 24).toByte()
    }

    fun getLe32(src: ByteArray, off: Int): Int =
        (src[off].toInt() and 0xFF) or
            ((src[off + 1].toInt() and 0xFF) shl 8) or
            ((src[off + 2].toInt() and 0xFF) shl 16) or
            ((src[off + 3].toInt() and 0xFF) shl 24)

    private fun putLe64(dst: ByteArray, off: Int, v: Long) {
        for (i in 0 until 8) dst[off + i] = (v ushr (8 * i)).toByte()
    }

    /** "key=value\n" lines. Keys and values must not contain line breaks. */
    fun encodeSettings(settings: Map<String, String>): ByteArray {
        val sb = StringBuilder()
        for ((k, v) in settings) {
            sb.append(k).append('=').append(v.replace('\n', ' ').replace('\r', ' ')).append('\n')
        }
        val bytes = sb.toString().toByteArray(Charsets.UTF_8)
        require(bytes.size <= TEXT_MAX) { "settings text too long" }
        return bytes
    }

    fun decodeSettings(text: String): Map<String, String> {
        val out = LinkedHashMap<String, String>()
        for (line in text.split('\n')) {
            val eq = line.indexOf('=')
            if (eq > 0) out[line.substring(0, eq)] = line.substring(eq + 1).trimEnd('\r')
        }
        return out
    }

    fun hello(settings: Map<String, String>): ByteArray {
        val text = encodeSettings(settings)
        val out = ByteArray(8 + text.size)
        MAGIC.copyInto(out)
        putLe32(out, 4, text.size)
        text.copyInto(out, 8)
        return out
    }

    // @MX:ANCHOR: [AUTO] Wire format of every phone-to-dongle message; must match dongle/src/proto.h byte for byte.
    // @MX:REASON: Used for video, parameter sets, pings and control; the dongle parses this header without negotiation.
    /**
     * A complete message, header and payload in one array so it leaves in one
     * write. The payload is `length` bytes of `payload` starting at `offset`.
     */
    fun message(
        type: Int,
        flags: Int = 0,
        ptsUs: Long = 0,
        payload: ByteArray? = null,
        offset: Int = 0,
        length: Int = payload?.size ?: 0,
    ): ByteArray {
        require(length in 0..PAYLOAD_MAX) { "payload too large" }
        val out = ByteArray(CLIENT_HEADER + length)
        out[0] = type.toByte()
        out[1] = flags.toByte()
        putLe32(out, 4, length)
        putLe64(out, 8, ptsUs)
        if (payload != null && length > 0) System.arraycopy(payload, offset, out, CLIENT_HEADER, length)
        return out
    }

    data class Beacon(val port: Int, val name: String)

    /** Parses "NBTMIRROR1 port=47800 name=host"; null when it is something else. */
    fun parseBeacon(text: String): Beacon? {
        val parts = text.trim().split(' ')
        if (parts.isEmpty() || parts[0] != BEACON_PREFIX) return null
        var port = DEFAULT_PORT
        var name = ""
        for (p in parts.drop(1)) {
            when {
                p.startsWith("port=") -> port = p.substring(5).toIntOrNull() ?: return null
                p.startsWith("name=") -> name = p.substring(5)
            }
        }
        return if (port in 1..65535) Beacon(port, name) else null
    }
}
