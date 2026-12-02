package com.issess.nbt.mirror

/**
 * Tells from consecutive status reports of the dongle whether the head unit
 * is reading the video file, and how fast the file is being used up.
 */
class ReadRate {
    private var lastReads = -1L
    private var lastOff = 0L
    private var lastMs = 0L
    private var idleSince = 0L
    private var bytesPerSecond = 0.0

    var reading = false
        private set

    fun reset() {
        lastReads = -1
        reading = false
        bytesPerSecond = 0.0
    }

    /** `reads` and `off` are the dongle's read counter and last read offset. */
    fun update(reads: Long, off: Long, nowMs: Long) {
        if (lastReads < 0) {
            idleSince = nowMs
        } else if (nowMs - lastMs < MIN_INTERVAL_MS) {
            return // not a new report: the screen also refreshes for other reasons
        } else if (reads != lastReads) {
            val advanced = off - lastOff
            // A jump is the player seeking or starting over, not playback.
            if (advanced in 1..MAX_STEP_BYTES) {
                val now = advanced * 1000.0 / (nowMs - lastMs)
                bytesPerSecond = if (bytesPerSecond == 0.0) now else bytesPerSecond * 0.8 + now * 0.2
            }
            reading = true
            idleSince = nowMs
        } else if (nowMs - idleSince > IDLE_MS) {
            reading = false
            bytesPerSecond = 0.0
        }
        lastReads = reads
        lastOff = off
        lastMs = nowMs
    }

    /** Minutes until the end of the file at the current pace; -1 while there is no estimate. */
    fun minutesLeft(bytesLeft: Long): Int =
        if (bytesPerSecond < 1000.0) -1 else (bytesLeft / bytesPerSecond / 60.0).toInt()

    private companion object {
        const val MIN_INTERVAL_MS = 500L
        const val IDLE_MS = 3000L
        const val MAX_STEP_BYTES = 64L shl 20
    }
}
