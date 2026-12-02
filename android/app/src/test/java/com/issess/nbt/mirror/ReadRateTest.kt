package com.issess.nbt.mirror

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class ReadRateTest {
    private val mib = 1L shl 20

    @Test
    fun firstReportSaysNothingYet() {
        val r = ReadRate()
        r.update(reads = 100, off = 5 * mib, nowMs = 1000)
        assertFalse(r.reading)
        assertEquals(-1, r.minutesLeft(1000 * mib))
    }

    @Test
    fun steadyReadingGivesTimeLeft() {
        val r = ReadRate()
        var off = 0L
        for (i in 0..10) {
            r.update(reads = 10L * i, off = off, nowMs = 1000L * i)
            off += mib // 1 MiB per second
        }
        assertTrue(r.reading)
        assertEquals(60, r.minutesLeft(3600 * mib))
    }

    @Test
    fun readingStopsAfterAQuietWhile() {
        val r = ReadRate()
        r.update(10, 0, 0)
        r.update(20, mib, 1000)
        assertTrue(r.reading)
        r.update(20, mib, 2000)
        r.update(20, mib, 3000)
        assertTrue("a short pause is not the end of playback", r.reading)
        r.update(20, mib, 5000)
        assertFalse(r.reading)
        assertEquals(-1, r.minutesLeft(1000 * mib))
    }

    @Test
    fun seeksDoNotCountAsPlayback() {
        val r = ReadRate()
        r.update(10, 0, 0)
        r.update(20, mib, 1000)
        r.update(30, 2000 * mib, 2000) // jump far ahead
        r.update(40, 10 * mib, 3000) // and back
        r.update(50, 11 * mib, 4000)
        assertTrue(r.reading)
        // Still about 1 MiB per second.
        assertEquals(10, r.minutesLeft(600 * mib))
    }

    @Test
    fun refreshesBetweenReportsAreIgnored() {
        val r = ReadRate()
        r.update(10, 0, 0)
        r.update(20, mib, 1000)
        r.update(20, mib, 1100) // same report shown again
        r.update(30, 2 * mib, 2000)
        assertEquals(10, r.minutesLeft(600 * mib))
    }

    @Test
    fun resetForgets() {
        val r = ReadRate()
        r.update(10, 0, 0)
        r.update(20, mib, 1000)
        r.reset()
        assertFalse(r.reading)
        r.update(30, 2 * mib, 2000)
        assertFalse(r.reading)
    }
}
