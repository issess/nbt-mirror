package com.issess.nbt.mirror.net

import java.io.DataInputStream
import java.io.IOException
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

/**
 * The dongle's side of the protocol, for tests: accepts connections, records
 * what the client sends and can talk back. Written from dongle/src/proto.h,
 * independently of the client's own encoding helpers.
 */
class FakeDongle(private val statusEveryMs: Long = 200) : AutoCloseable {
    class Received(val type: Int, val flags: Int, val ptsUs: Long, val payload: ByteArray) {
        val text get() = String(payload, Charsets.UTF_8)
    }

    private val server = ServerSocket(0, 4, InetAddress.getLoopbackAddress())
    val port: Int get() = server.localPort

    /** One entry per connection: the hello text. */
    val hellos = LinkedBlockingQueue<String>()
    val messages = LinkedBlockingQueue<Received>()
    val connections = AtomicInteger()

    /** While true the fake reads nothing, like a link that has stalled. */
    @Volatile var paused = false

    @Volatile private var current: Socket? = null
    @Volatile private var closed = false

    private val acceptor = Thread({
        while (!closed) {
            try {
                val s = server.accept()
                current = s
                connections.incrementAndGet()
                Thread({ serve(s) }, "fake-dongle-conn").apply { isDaemon = true }.start()
            } catch (_: IOException) {
                return@Thread
            }
        }
    }, "fake-dongle-accept").apply {
        isDaemon = true
        start()
    }

    private val ticker = Thread({
        while (!closed) {
            Thread.sleep(statusEveryMs)
            if (statusEveryMs > 0) send(0x82, "ver=1\nsrc=phone\nreads=7\n".toByteArray())
        }
    }, "fake-dongle-status").apply {
        isDaemon = true
        if (statusEveryMs > 0) start()
    }

    private fun serve(s: Socket) {
        try {
            val input = DataInputStream(s.getInputStream())
            val head = ByteArray(8)
            input.readFully(head)
            check(String(head, 0, 4, Charsets.US_ASCII) == "NBT1") { "bad magic" }
            val hello = ByteArray(le32(head, 4))
            input.readFully(hello)
            hellos.add(String(hello, Charsets.UTF_8))

            val header = ByteArray(16)
            while (true) {
                while (paused) Thread.sleep(10)
                input.readFully(header)
                val payload = ByteArray(le32(header, 4))
                input.readFully(payload)
                var pts = 0L
                for (i in 7 downTo 0) pts = (pts shl 8) or (header[8 + i].toLong() and 0xFF)
                val type = header[0].toInt() and 0xFF
                if (type != 2) messages.add(Received(type, header[1].toInt() and 0xFF, pts, payload)) // pings are noise
            }
        } catch (_: IOException) {
        } catch (_: InterruptedException) {
        }
    }

    private fun le32(b: ByteArray, off: Int): Int =
        (b[off].toInt() and 0xFF) or ((b[off + 1].toInt() and 0xFF) shl 8) or
            ((b[off + 2].toInt() and 0xFF) shl 16) or ((b[off + 3].toInt() and 0xFF) shl 24)

    /** Sends one dongle-to-phone message on the current connection. */
    fun send(type: Int, payload: ByteArray = ByteArray(0)) {
        val s = current ?: return
        val out = ByteArray(8 + payload.size)
        out[0] = type.toByte()
        out[4] = payload.size.toByte()
        out[5] = (payload.size ushr 8).toByte()
        out[6] = (payload.size ushr 16).toByte()
        out[7] = (payload.size ushr 24).toByte()
        payload.copyInto(out, 8)
        try {
            synchronized(s) { s.getOutputStream().write(out) }
        } catch (_: IOException) {
        }
    }

    /** Sends raw bytes, for malformed input. */
    fun sendRaw(bytes: ByteArray) {
        val s = current ?: return
        try {
            synchronized(s) { s.getOutputStream().write(bytes) }
        } catch (_: IOException) {
        }
    }

    fun dropConnection() {
        try {
            current?.close()
        } catch (_: IOException) {
        }
    }

    fun nextMessage(timeoutMs: Long = 3000): Received? = messages.poll(timeoutMs, TimeUnit.MILLISECONDS)

    fun nextHello(timeoutMs: Long = 5000): String? = hellos.poll(timeoutMs, TimeUnit.MILLISECONDS)

    override fun close() {
        closed = true
        paused = false
        dropConnection()
        server.close()
    }
}
