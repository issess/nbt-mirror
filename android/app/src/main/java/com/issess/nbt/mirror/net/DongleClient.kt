package com.issess.nbt.mirror.net

import java.io.BufferedInputStream
import java.io.DataInputStream
import java.io.IOException
import java.net.InetSocketAddress
import java.net.Socket
import java.util.ArrayDeque
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.locks.ReentrantLock
import javax.net.SocketFactory
import kotlin.concurrent.withLock

/**
 * Keeps a connection to the dongle alive and sends it the video.
 *
 * A mirror is only useful when it is current, so nothing is ever delivered
 * late: when the link cannot keep up, everything queued is thrown away and
 * sending resumes with the next key frame. The same happens after every
 * reconnect.
 *
 * Plain java.net code without Android dependencies, so it also runs in unit
 * tests against the real dongle daemon.
 */
class DongleClient(
    /** Where to look for the dongle, in order of preference. Asked before every attempt. */
    private val endpoints: () -> List<Endpoint>,
    /** Settings sent in the hello: stream description and tuning values. */
    private val helloSettings: () -> Map<String, String>,
    private val listener: Listener,
) {
    /** A null factory means an ordinary socket on the default network. */
    data class Endpoint(val host: String, val port: Int, val factory: SocketFactory? = null)

    /** Called on the client's own threads. */
    interface Listener {
        fun onConnecting(endpoint: Endpoint) {}
        fun onConnected(endpoint: Endpoint)
        fun onDisconnected(reason: String)

        /** The stream has to restart: produce a key frame as soon as possible. */
        fun onKeyFrameNeeded()
        fun onStatus(values: Map<String, String>)
        fun onLog(line: String)
    }

    private class Msg(val bytes: ByteArray, val video: Boolean)

    private val lock = ReentrantLock()
    private val notEmpty = lock.newCondition()
    private val queue = ArrayDeque<Msg>()
    private var queuedFrames = 0
    private var queuedBytes = 0
    private var config: ByteArray? = null
    private var waitingForKey = true
    private var lastKeyAskNs = 0L

    @Volatile private var running = false
    @Volatile private var socket: Socket? = null
    private var thread: Thread? = null

    @Volatile
    var isConnected = false
        private set

    val framesSent = AtomicLong()
    val framesDropped = AtomicLong()
    val bytesSent = AtomicLong()

    fun start() {
        if (running) return
        running = true
        thread = Thread(::run, "dongle-client").apply {
            isDaemon = true
            start()
        }
    }

    fun stop() {
        running = false
        closeQuietly(socket)
        lock.withLock { notEmpty.signalAll() }
        thread?.let {
            it.interrupt()
            it.join(2000)
        }
        thread = null
    }

    /**
     * Parameter sets (SPS and PPS) as the encoder announces them. Remembered
     * and sent first on every connection, because the dongle needs them to
     * recognise key frames that do not carry their own.
     */
    fun setConfig(data: ByteArray) {
        val msg = Proto.message(Proto.C_VIDEO, Proto.FLAG_CONFIG, 0, data)
        lock.withLock {
            config = msg
            if (isConnected) {
                queue.add(Msg(msg, video = false))
                notEmpty.signal()
            }
        }
    }

    // @MX:NOTE: [AUTO] Called on the encoder's thread for every frame. It must never block; a link that is
    // behind loses whole frames up to the next key frame (MAX_QUEUED_FRAMES, MAX_QUEUED_BYTES).
    /** Queues one access unit. Never blocks; drops when it would be late anyway. */
    fun sendVideo(data: ByteArray, offset: Int, length: Int, key: Boolean, ptsUs: Long) {
        var askKey = false
        lock.withLock {
            if (!isConnected) {
                framesDropped.incrementAndGet()
                return
            }
            if (!waitingForKey && (queuedFrames >= MAX_QUEUED_FRAMES || queuedBytes + length > MAX_QUEUED_BYTES)) {
                // The link is too slow. What is queued is already old: discard it.
                val it = queue.iterator()
                while (it.hasNext()) {
                    if (it.next().video) {
                        it.remove()
                        framesDropped.incrementAndGet()
                    }
                }
                queuedFrames = 0
                queuedBytes = 0
                waitingForKey = true
            }
            if (waitingForKey) {
                if (!key) {
                    framesDropped.incrementAndGet()
                    val now = System.nanoTime()
                    if (now - lastKeyAskNs > KEY_ASK_INTERVAL_NS) {
                        lastKeyAskNs = now
                        askKey = true
                    }
                } else {
                    waitingForKey = false
                }
            }
            if (!waitingForKey) {
                val flags = if (key) Proto.FLAG_KEY else 0
                queue.add(Msg(Proto.message(Proto.C_VIDEO, flags, ptsUs, data, offset, length), video = true))
                queuedFrames++
                queuedBytes += length
                notEmpty.signal()
            }
        }
        if (askKey) listener.onKeyFrameNeeded()
    }

    /** Sends settings to a running dongle: tuning values, or drain_ms. */
    fun sendControl(values: Map<String, String>) {
        val msg = Proto.message(Proto.C_CONTROL, payload = Proto.encodeSettings(values))
        lock.withLock {
            if (isConnected) {
                queue.add(Msg(msg, video = false))
                notEmpty.signal()
            }
        }
    }

    private fun run() {
        while (running) {
            var sock: Socket? = null
            var endpoint: Endpoint? = null
            for (e in endpoints()) {
                if (!running) break
                listener.onConnecting(e)
                sock = connect(e)
                if (sock != null) {
                    endpoint = e
                    break
                }
            }
            if (sock == null || endpoint == null) {
                pause(RETRY_MS)
                continue
            }

            socket = sock
            var reason = "closed"
            try {
                serve(sock, endpoint)
            } catch (e: IOException) {
                reason = e.message ?: e.javaClass.simpleName
            } finally {
                lock.withLock {
                    isConnected = false
                    queue.clear()
                    queuedFrames = 0
                    queuedBytes = 0
                }
                closeQuietly(sock)
                socket = null
            }
            if (running) {
                listener.onDisconnected(reason)
                pause(RETRY_MS)
            }
        }
    }

    private fun connect(e: Endpoint): Socket? {
        var s: Socket? = null
        return try {
            s = e.factory?.createSocket() ?: Socket()
            socket = s // lets stop() abort the attempt
            s.tcpNoDelay = true
            // A small send buffer makes a slow link show up in our queue, where we can react to it.
            s.sendBufferSize = SEND_BUFFER
            // The dongle reports its status every second; silence means the link is dead.
            s.soTimeout = SILENCE_TIMEOUT_MS
            s.connect(InetSocketAddress(e.host, e.port), CONNECT_TIMEOUT_MS)
            s
        } catch (_: IOException) {
            socket = null
            closeQuietly(s)
            null
        } catch (_: RuntimeException) {
            socket = null
            closeQuietly(s) // unresolvable host, security restrictions
            null
        }
    }

    private fun serve(sock: Socket, endpoint: Endpoint) {
        val out = sock.getOutputStream()
        out.write(Proto.hello(helloSettings()))
        out.flush()

        lock.withLock {
            queue.clear()
            queuedFrames = 0
            queuedBytes = 0
            waitingForKey = true
            lastKeyAskNs = System.nanoTime()
            config?.let { queue.add(Msg(it, video = false)) }
            isConnected = true
        }
        listener.onConnected(endpoint)
        listener.onKeyFrameNeeded()

        val reader = Thread({ readLoop(sock) }, "dongle-reader").apply {
            isDaemon = true
            start()
        }
        try {
            val ping = Proto.message(Proto.C_PING)
            while (running) {
                val msg = lock.withLock {
                    if (queue.isEmpty()) notEmpty.await(PING_MS, TimeUnit.MILLISECONDS)
                    val m = queue.poll()
                    if (m != null && m.video) {
                        queuedFrames--
                        queuedBytes -= m.bytes.size - Proto.CLIENT_HEADER
                    }
                    m
                }
                if (msg == null) {
                    out.write(ping) // also notices a connection the reader has closed
                } else {
                    out.write(msg.bytes)
                    bytesSent.addAndGet(msg.bytes.size.toLong())
                    if (msg.video) framesSent.incrementAndGet()
                }
            }
        } catch (_: InterruptedException) {
            // stop() was called
        } finally {
            closeQuietly(sock)
            reader.join(1000)
        }
    }

    private fun readLoop(sock: Socket) {
        try {
            val input = DataInputStream(BufferedInputStream(sock.getInputStream()))
            val header = ByteArray(Proto.SERVER_HEADER)
            while (true) {
                input.readFully(header)
                val type = header[0].toInt() and 0xFF
                val length = Proto.getLe32(header, 4)
                if (length < 0 || length > Proto.SERVER_PAYLOAD_MAX) throw IOException("bad message length")
                val payload = ByteArray(length)
                input.readFully(payload)
                when (type) {
                    Proto.S_KEY_REQUEST -> listener.onKeyFrameNeeded()
                    Proto.S_STATUS -> listener.onStatus(Proto.decodeSettings(String(payload, Charsets.UTF_8)))
                    Proto.S_LOG -> listener.onLog(String(payload, Charsets.UTF_8))
                }
            }
        } catch (_: IOException) {
            // closed, reset, or nothing received for SILENCE_TIMEOUT_MS
        } finally {
            closeQuietly(sock) // makes the writer fail and reconnect
        }
    }

    private fun pause(ms: Long) {
        try {
            Thread.sleep(ms)
        } catch (_: InterruptedException) {
            // stop() was called; the loop condition ends the thread
        }
    }

    private fun closeQuietly(s: Socket?) {
        try {
            s?.close()
        } catch (_: IOException) {
        }
    }

    companion object {
        /** About a third of a second at 30 fps: more than that queued means the link is behind. */
        const val MAX_QUEUED_FRAMES = 10
        const val MAX_QUEUED_BYTES = 1 shl 20
        private const val SEND_BUFFER = 64 * 1024
        private const val CONNECT_TIMEOUT_MS = 2500
        private const val SILENCE_TIMEOUT_MS = 4000
        private const val PING_MS = 1000L
        private const val RETRY_MS = 1000L
        private const val KEY_ASK_INTERVAL_NS = 500_000_000L
    }
}
