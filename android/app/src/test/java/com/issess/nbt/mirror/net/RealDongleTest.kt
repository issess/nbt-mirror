package com.issess.nbt.mirror.net

import java.io.File
import java.net.ServerSocket
import java.util.concurrent.TimeUnit
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeTrue
import org.junit.Test

/**
 * The client against the real dongle daemon (network side only, no USB).
 * Runs when NBTMIRRORD_BIN points at dongle/build/nbtmirrord; skipped otherwise.
 */
class RealDongleTest {
    private fun nal(type: Int, vararg body: Int): ByteArray =
        byteArrayOf(0, 0, 0, 1, type.toByte()) + body.map { it.toByte() }.toByteArray()

    // Enough of an H.264 stream for the dongle, which looks at NAL unit types only.
    private val sps = nal(0x67, 0x42, 0xC0, 0x1E, 0x11)
    private val pps = nal(0x68, 0xCE, 0x3C, 0x80)
    private val idr = nal(0x65, 0x88, 0x84, 0x21, 0x43, 0x10)
    private val delta = nal(0x41, 0x9A, 0x24, 0x6C, 0x41)

    @Test
    fun theDaemonAcceptsTheStreamAndTheSettings() {
        val bin = System.getProperty("nbtmirrord.bin")
        assumeTrue("NBTMIRRORD_BIN is not set", bin != null && File(bin).canExecute())

        val port = ServerSocket(0).use { it.localPort }
        val log = File.createTempFile("nbtmirrord", ".log")
        val daemon = ProcessBuilder(bin, "--no-usb", "--no-standby", "--port", port.toString())
            .redirectErrorStream(true)
            .redirectOutput(log)
            .start()
        try {
            val rec = Recorder()
            val hello = linkedMapOf(
                "device" to "unit test", "width" to "848", "height" to "480", "fps" to "30", "cushion_ms" to "120",
            )
            val c = DongleClient({ listOf(DongleClient.Endpoint("127.0.0.1", port)) }, { hello }, rec)
            c.setConfig(sps + pps)
            c.start()
            try {
                assertTrue("connects to the daemon\n${log.readText()}", await(8000) { c.isConnected })

                val first = rec.awaitStatus { true }
                assertNotNull("the daemon reports its status", first)
                assertEquals("1", first!!["ver"])
                assertNotNull("settings from the hello are applied", rec.awaitStatus { it["cushion_ms"] == "120" })

                for (i in 0 until 30) {
                    val au = if (i == 0) idr else delta
                    c.sendVideo(au, 0, au.size, key = i == 0, ptsUs = i * 33_333L)
                    Thread.sleep(5)
                }
                val seen = rec.awaitStatus { it["aus_in"] == "30" }
                assertNotNull("every access unit arrived exactly once: ${rec.statuses}\n${log.readText()}", seen)
                assertEquals("phone", seen!!["src"])
                assertEquals("0", seen["aus_dropped"])

                c.sendControl(linkedMapOf("max_wait_ms" to "33", "pad" to "zeros"))
                assertNotNull(
                    "settings can be changed while connected",
                    rec.awaitStatus { it["max_wait_ms"] == "33" && it["pad"] == "zeros" },
                )
                assertEquals(0L, c.framesDropped.get())
                assertEquals(30L, c.framesSent.get())
            } finally {
                c.stop()
            }
        } finally {
            daemon.destroy()
            daemon.waitFor(3, TimeUnit.SECONDS)
            log.delete()
        }
    }
}
