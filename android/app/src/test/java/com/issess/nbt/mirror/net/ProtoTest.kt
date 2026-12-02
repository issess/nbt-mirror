package com.issess.nbt.mirror.net

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Test

class ProtoTest {
    @Test
    fun helloIsMagicLengthAndText() {
        val hello = Proto.hello(linkedMapOf("width" to "848", "fps" to "30"))
        val text = "width=848\nfps=30\n".toByteArray()
        assertEquals("NBT1", String(hello, 0, 4, Charsets.US_ASCII))
        assertEquals(text.size, Proto.getLe32(hello, 4))
        assertArrayEquals(text, hello.copyOfRange(8, hello.size))
    }

    @Test
    fun messageHeaderLayoutMatchesTheDongle() {
        val payload = byteArrayOf(9, 8, 7, 6, 5)
        val msg = Proto.message(Proto.C_VIDEO, Proto.FLAG_KEY, 0x0102030405060708L, payload, 1, 3)
        assertEquals(Proto.CLIENT_HEADER + 3, msg.size)
        val expectedHeader = byteArrayOf(
            1, 1, 0, 0, // type, flags, reserved
            3, 0, 0, 0, // length, little endian
            8, 7, 6, 5, 4, 3, 2, 1, // pts, little endian
        )
        assertArrayEquals(expectedHeader, msg.copyOfRange(0, Proto.CLIENT_HEADER))
        assertArrayEquals(byteArrayOf(8, 7, 6), msg.copyOfRange(Proto.CLIENT_HEADER, msg.size))
    }

    @Test
    fun emptyMessageIsJustAHeader() {
        val ping = Proto.message(Proto.C_PING)
        assertEquals(Proto.CLIENT_HEADER, ping.size)
        assertEquals(2, ping[0].toInt())
        assertEquals(0, Proto.getLe32(ping, 4))
    }

    @Test
    fun oversizedPayloadIsRefused() {
        val big = ByteArray(Proto.PAYLOAD_MAX + 1)
        assertThrows(IllegalArgumentException::class.java) { Proto.message(Proto.C_VIDEO, payload = big) }
    }

    @Test
    fun little32RoundTripsHighBits() {
        val buf = ByteArray(4)
        Proto.putLe32(buf, 0, 0xFEDCBA98.toInt())
        assertArrayEquals(byteArrayOf(0x98.toByte(), 0xBA.toByte(), 0xDC.toByte(), 0xFE.toByte()), buf)
        assertEquals(0xFEDCBA98.toInt(), Proto.getLe32(buf, 0))
    }

    @Test
    fun settingsRoundTrip() {
        val settings = linkedMapOf("max_wait_ms" to "40", "pad" to "zeros", "device" to "Pixel 8")
        val decoded = Proto.decodeSettings(String(Proto.encodeSettings(settings), Charsets.UTF_8))
        assertEquals(settings, decoded)
    }

    @Test
    fun lineBreaksInValuesCannotInjectSettings() {
        val text = String(Proto.encodeSettings(mapOf("device" to "x\nmax_wait_ms=5")), Charsets.UTF_8)
        assertEquals(mapOf("device" to "x max_wait_ms=5"), Proto.decodeSettings(text))
    }

    @Test
    fun statusTextWithUnknownAndEmptyLines() {
        val decoded = Proto.decodeSettings("ver=1\n\nsrc=phone\r\ngarbage\nfile=MIRROR.MP4\n=x\n")
        assertEquals(mapOf("ver" to "1", "src" to "phone", "file" to "MIRROR.MP4"), decoded)
    }

    @Test
    fun settingsTextHasALimit() {
        val long = "v".repeat(Proto.TEXT_MAX)
        assertThrows(IllegalArgumentException::class.java) { Proto.encodeSettings(mapOf("k" to long)) }
    }

    @Test
    fun beaconParsing() {
        assertEquals(Proto.Beacon(47800, "pi"), Proto.parseBeacon("NBTMIRROR1 port=47800 name=pi"))
        assertEquals(Proto.Beacon(5000, ""), Proto.parseBeacon("NBTMIRROR1 port=5000\n"))
        assertEquals(Proto.Beacon(Proto.DEFAULT_PORT, "x"), Proto.parseBeacon("NBTMIRROR1 name=x future=1"))
        assertNull(Proto.parseBeacon("NBTMIRROR2 port=47800 name=pi"))
        assertNull(Proto.parseBeacon("NBTMIRROR1 port=0"))
        assertNull(Proto.parseBeacon("NBTMIRROR1 port=70000"))
        assertNull(Proto.parseBeacon("NBTMIRROR1 port=abc"))
        assertNull(Proto.parseBeacon(""))
    }
}
