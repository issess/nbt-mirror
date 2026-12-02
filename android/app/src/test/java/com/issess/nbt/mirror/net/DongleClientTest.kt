package com.issess.nbt.mirror.net

import java.net.ServerSocket
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class Recorder : DongleClient.Listener {
    val connecting = CopyOnWriteArrayList<Int>()
    val connected = AtomicInteger()
    val disconnected = LinkedBlockingQueue<String>()
    val keyRequests = AtomicInteger()
    val statuses = LinkedBlockingQueue<Map<String, String>>()
    val logs = LinkedBlockingQueue<String>()

    override fun onConnecting(endpoint: DongleClient.Endpoint) {
        connecting.add(endpoint.port)
    }

    override fun onConnected(endpoint: DongleClient.Endpoint) {
        connected.incrementAndGet()
    }

    override fun onDisconnected(reason: String) {
        disconnected.add(reason)
    }

    override fun onKeyFrameNeeded() {
        keyRequests.incrementAndGet()
    }

    override fun onStatus(values: Map<String, String>) {
        statuses.add(values)
    }

    override fun onLog(line: String) {
        logs.add(line)
    }

    fun awaitStatus(timeoutMs: Long = 4000, condition: (Map<String, String>) -> Boolean): Map<String, String>? {
        val deadline = System.nanoTime() + timeoutMs * 1_000_000
        while (true) {
            val left = (deadline - System.nanoTime()) / 1_000_000
            if (left <= 0) return null
            val s = statuses.poll(left, TimeUnit.MILLISECONDS) ?: return null
            if (condition(s)) return s
        }
    }
}

fun await(timeoutMs: Long = 4000, condition: () -> Boolean): Boolean {
    val deadline = System.nanoTime() + timeoutMs * 1_000_000
    while (System.nanoTime() < deadline) {
        if (condition()) return true
        Thread.sleep(5)
    }
    return condition()
}

class DongleClientTest {
    private val config = byteArrayOf(0, 0, 0, 1, 0x67, 1, 2, 3, 0, 0, 0, 1, 0x68, 4, 5)

    private fun client(
        dongle: FakeDongle,
        rec: Recorder,
        hello: Map<String, String> = linkedMapOf("width" to "848"),
    ) = DongleClient({ listOf(DongleClient.Endpoint("127.0.0.1", dongle.port)) }, { hello }, rec)

    /** A frame whose first four bytes are its number. */
    private fun frame(seq: Int, size: Int = 64): ByteArray = ByteArray(size).also { Proto.putLe32(it, 0, seq) }

    private fun DongleClient.send(seq: Int, key: Boolean, size: Int = 64) =
        sendVideo(frame(seq, size), 0, size, key, seq * 1000L)

    private fun connect(c: DongleClient, rec: Recorder, connections: Int = 1) {
        c.start()
        assertTrue("connects", await { c.isConnected && rec.connected.get() == connections })
    }

    @Test
    fun helloThenParameterSetsThenAKeyFrame() {
        FakeDongle().use { d ->
            val rec = Recorder()
            val c = client(d, rec, linkedMapOf("width" to "848", "max_wait_ms" to "40"))
            c.setConfig(config)
            try {
                connect(c, rec)
                assertEquals("width=848\nmax_wait_ms=40\n", d.nextHello())

                val first = d.nextMessage()!!
                assertEquals(Proto.C_VIDEO, first.type)
                assertEquals(Proto.FLAG_CONFIG, first.flags)
                assertArrayEquals(config, first.payload)
                assertTrue("asks the encoder for a key frame on connect", rec.keyRequests.get() >= 1)

                c.send(1, key = false) // undecodable without a key frame before it
                c.send(2, key = true)
                c.send(3, key = false)

                val key = d.nextMessage()!!
                assertEquals(Proto.FLAG_KEY, key.flags)
                assertEquals(2000L, key.ptsUs)
                assertArrayEquals(frame(2), key.payload)
                val delta = d.nextMessage()!!
                assertEquals(0, delta.flags)
                assertEquals(3000L, delta.ptsUs)
                assertArrayEquals(frame(3), delta.payload)

                assertEquals(1L, c.framesDropped.get())
                assertTrue(await { c.framesSent.get() == 2L })
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun sendsOnlyTheGivenSliceOfTheBuffer() {
        FakeDongle().use { d ->
            val rec = Recorder()
            val c = client(d, rec)
            try {
                connect(c, rec)
                val buffer = ByteArray(100) { it.toByte() }
                c.sendVideo(buffer, 10, 20, key = true, ptsUs = 5)
                assertArrayEquals(buffer.copyOfRange(10, 30), d.nextMessage()!!.payload)
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun framesWithoutAConnectionAreDropped() {
        val rec = Recorder()
        val c = DongleClient({ emptyList() }, { emptyMap() }, rec)
        c.send(1, key = true)
        c.sendControl(mapOf("drain_ms" to "1000"))
        assertEquals(1L, c.framesDropped.get())
        assertEquals(0L, c.framesSent.get())
    }

    @Test
    fun parameterSetsThatArriveLaterAreSentInOrder() {
        FakeDongle().use { d ->
            val rec = Recorder()
            val c = client(d, rec)
            try {
                connect(c, rec)
                c.setConfig(config)
                c.send(1, key = true)
                assertEquals(Proto.FLAG_CONFIG, d.nextMessage()!!.flags)
                assertEquals(Proto.FLAG_KEY, d.nextMessage()!!.flags)
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun messagesFromTheDongleReachTheListener() {
        FakeDongle().use { d ->
            val rec = Recorder()
            val c = client(d, rec)
            try {
                connect(c, rec)
                val status = rec.statuses.poll(3, TimeUnit.SECONDS)
                assertEquals(mapOf("ver" to "1", "src" to "phone", "reads" to "7"), status)

                val before = rec.keyRequests.get()
                d.send(0x90, byteArrayOf(1, 2, 3)) // a type from the future is skipped
                d.send(Proto.S_KEY_REQUEST)
                d.send(Proto.S_LOG, "usb: configured".toByteArray())
                assertTrue(await { rec.keyRequests.get() == before + 1 })
                assertEquals("usb: configured", rec.logs.poll(3, TimeUnit.SECONDS))
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun controlMessagesCarrySettingsText() {
        FakeDongle().use { d ->
            val rec = Recorder()
            val c = client(d, rec)
            try {
                connect(c, rec)
                c.sendControl(linkedMapOf("max_wait_ms" to "33", "pad" to "zeros"))
                val m = d.nextMessage()!!
                assertEquals(Proto.C_CONTROL, m.type)
                assertEquals("max_wait_ms=33\npad=zeros\n", m.text)
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun aStalledLinkLosesFramesButNeverTheStreamStructure() {
        FakeDongle().use { d ->
            val rec = Recorder()
            val c = client(d, rec)
            try {
                connect(c, rec)
                val size = 200_000
                d.paused = true
                // Longer than the client's pause between two key frame requests.
                for (i in 0 until 150) {
                    c.send(i, key = i % 10 == 0, size = size)
                    Thread.sleep(5)
                }
                assertTrue("frames were dropped while the link was stalled", c.framesDropped.get() > 0)
                assertTrue("the encoder was asked to start over", rec.keyRequests.get() >= 2)

                d.paused = false
                for (i in 150 until 200) {
                    c.send(i, key = i % 10 == 0, size = size)
                    Thread.sleep(10)
                }

                var previous = -1
                var gaps = 0
                var received = 0
                while (true) {
                    val m = d.nextMessage(1000) ?: break
                    assertEquals(Proto.C_VIDEO, m.type)
                    assertEquals(size, m.payload.size)
                    val seq = Proto.getLe32(m.payload, 0)
                    assertTrue("frames stay in order", seq > previous)
                    assertEquals("flags belong to the frame", seq % 10 == 0, m.flags and Proto.FLAG_KEY != 0)
                    if (seq != previous + 1) {
                        gaps++
                        assertTrue("after a gap the stream resumes with a key frame ($previous -> $seq)", seq % 10 == 0)
                    }
                    previous = seq
                    received++
                }
                assertTrue("there was a gap", gaps >= 1)
                assertEquals("the stream is live again at the end", 199, previous)
                assertEquals(received.toLong(), c.framesSent.get())
                assertEquals(200L, c.framesSent.get() + c.framesDropped.get())
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun reconnectsAndStartsOverCleanly() {
        FakeDongle().use { d ->
            val rec = Recorder()
            val c = client(d, rec)
            c.setConfig(config)
            try {
                connect(c, rec)
                assertNotNull(d.nextHello())
                assertEquals(Proto.FLAG_CONFIG, d.nextMessage()!!.flags)
                c.send(1, key = true)
                assertEquals(Proto.FLAG_KEY, d.nextMessage()!!.flags)
                val asked = rec.keyRequests.get()

                d.dropConnection()
                assertNotNull("notices the loss", rec.disconnected.poll(5, TimeUnit.SECONDS))
                assertTrue("comes back", await(6000) { c.isConnected && rec.connected.get() == 2 })
                assertNotNull(d.nextHello())
                assertEquals(2, d.connections.get())

                assertEquals("parameter sets again", Proto.FLAG_CONFIG, d.nextMessage()!!.flags)
                assertTrue("a key frame again", rec.keyRequests.get() > asked)
                c.send(2, key = false)
                c.send(3, key = true)
                val m = d.nextMessage()!!
                assertEquals(Proto.FLAG_KEY, m.flags)
                assertEquals(3, Proto.getLe32(m.payload, 0))
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun aSilentDongleIsGivenUp() {
        FakeDongle(statusEveryMs = 0).use { d ->
            val rec = Recorder()
            val c = client(d, rec)
            try {
                connect(c, rec)
                assertNotNull("silence ends the connection", rec.disconnected.poll(8, TimeUnit.SECONDS))
                assertTrue(await(6000) { d.connections.get() == 2 })
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun nonsenseFromTheDongleEndsTheConnection() {
        FakeDongle().use { d ->
            val rec = Recorder()
            val c = client(d, rec)
            try {
                connect(c, rec)
                d.sendRaw(byteArrayOf(0x82.toByte(), 0, 0, 0, -1, -1, -1, 0x7F)) // 2 GiB of status
                assertNotNull(rec.disconnected.poll(5, TimeUnit.SECONDS))
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun endpointsAreTriedInOrder() {
        val closedPort = ServerSocket(0).use { it.localPort }
        FakeDongle().use { d ->
            val rec = Recorder()
            val c = DongleClient(
                {
                    listOf(
                        DongleClient.Endpoint("127.0.0.1", closedPort),
                        DongleClient.Endpoint("127.0.0.1", d.port),
                    )
                },
                { emptyMap() }, rec,
            )
            try {
                connect(c, rec)
                assertEquals(listOf(closedPort, d.port), rec.connecting.toList())
                assertEquals("", d.nextHello())
            } finally {
                c.stop()
            }
        }
    }

    @Test
    fun stopIsPromptWhetherConnectedOrSearching() {
        val closedPort = ServerSocket(0).use { it.localPort }
        val rec = Recorder()
        val searching = DongleClient({ listOf(DongleClient.Endpoint("127.0.0.1", closedPort)) }, { emptyMap() }, rec)
        searching.start()
        assertTrue(await { rec.connecting.size >= 1 })
        var t0 = System.nanoTime()
        searching.stop()
        assertTrue("stop while searching", System.nanoTime() - t0 < 1_500_000_000L)

        FakeDongle().use { d ->
            val rec2 = Recorder()
            val c = client(d, rec2)
            connect(c, rec2)
            t0 = System.nanoTime()
            c.stop()
            assertTrue("stop while connected", System.nanoTime() - t0 < 1_500_000_000L)
            assertNull("stopping is not a lost connection", rec2.disconnected.poll(300, TimeUnit.MILLISECONDS))
            c.send(1, key = true)
            assertNull(d.nextMessage(300))
        }
    }
}
