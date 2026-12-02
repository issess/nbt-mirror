package com.issess.nbt.mirror

import android.os.Handler
import android.os.Looper
import java.util.ArrayDeque
import java.util.concurrent.CopyOnWriteArraySet

/**
 * What the service knows, for the activity to show. The service writes from
 * its worker threads; listeners are always called on the main thread.
 */
// @MX:WARN: [AUTO] Process-wide mutable state, written by the service's threads and read by the activity.
// @MX:REASON: Safe only while every field stays volatile or lock-guarded and listeners run on the main thread.
object MirrorState {
    enum class Phase { IDLE, SEARCHING, CONNECTED }

    @Volatile var phase = Phase.IDLE
        private set

    /** Address of the dongle while connected, or what is being tried. */
    @Volatile var endpoint = ""
        private set

    /** Why mirroring ended, when it did not end by request. */
    @Volatile var lastError: String? = null
        private set

    /** The dongle's most recent status report. */
    @Volatile var dongle: Map<String, String> = emptyMap()
        private set

    @Volatile var framesSent = 0L
        private set

    @Volatile var framesDropped = 0L
        private set

    private val logLines = ArrayDeque<String>()
    private val listeners = CopyOnWriteArraySet<() -> Unit>()
    private val main = Handler(Looper.getMainLooper())
    private val notify = Runnable { listeners.forEach { it() } }

    val isRunning get() = phase != Phase.IDLE

    fun addListener(l: () -> Unit) = listeners.add(l)
    fun removeListener(l: () -> Unit) = listeners.remove(l)

    fun logText(): String = synchronized(logLines) { logLines.joinToString("\n") }

    fun setPhase(p: Phase, where: String = endpoint) {
        phase = p
        endpoint = where
        if (p == Phase.IDLE) dongle = emptyMap()
        changed()
    }

    fun setError(message: String?) {
        lastError = message
        changed()
    }

    fun setDongle(values: Map<String, String>, sent: Long, dropped: Long) {
        dongle = values
        framesSent = sent
        framesDropped = dropped
        changed()
    }

    fun log(line: String) {
        synchronized(logLines) {
            if (logLines.size >= MAX_LOG_LINES) logLines.removeFirst()
            logLines.addLast(line)
        }
        changed()
    }

    /** Coalesces bursts of updates into one refresh. */
    private fun changed() {
        main.removeCallbacks(notify)
        main.post(notify)
    }

    private const val MAX_LOG_LINES = 80
}
