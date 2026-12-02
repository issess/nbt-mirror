package com.issess.nbt.mirror

import android.content.Context

/** User settings. Defaults match what the dongle is set up with by its install script. */
class Prefs(context: Context) {
    private val sp = context.getSharedPreferences("settings", Context.MODE_PRIVATE)

    /** Empty means: find the dongle (beacon, then the Wi-Fi gateway, then the default address). */
    var host: String
        get() = sp.getString("host", "") ?: ""
        set(v) = sp.edit().putString("host", v.trim()).apply()

    var port: Int
        get() = sp.getInt("port", com.issess.nbt.mirror.net.Proto.DEFAULT_PORT)
        set(v) = sp.edit().putInt("port", v.coerceIn(1, 65535)).apply()

    /** When set, the app joins this Wi-Fi network itself instead of using the current one. */
    var ssid: String
        get() = sp.getString("ssid", "") ?: ""
        set(v) = sp.edit().putString("ssid", v.trim()).apply()

    var passphrase: String
        get() = sp.getString("psk", "") ?: ""
        set(v) = sp.edit().putString("psk", v).apply()

    var sizeIndex: Int
        get() = sp.getInt("size", 0).coerceIn(0, SIZES.size - 1)
        set(v) = sp.edit().putInt("size", v).apply()

    var fpsIndex: Int
        get() = sp.getInt("fps", 0).coerceIn(0, FRAME_RATES.size - 1)
        set(v) = sp.edit().putInt("fps", v).apply()

    var bitrateIndex: Int
        get() = sp.getInt("bitrate", 1).coerceIn(0, BITRATES_KBPS.size - 1)
        set(v) = sp.edit().putInt("bitrate", v).apply()

    var keepScreenOn: Boolean
        get() = sp.getBoolean("keep_screen_on", true)
        set(v) = sp.edit().putBoolean("keep_screen_on", v).apply()

    var maxWaitMs: Int
        get() = sp.getInt("max_wait_ms", 80)
        set(v) = sp.edit().putInt("max_wait_ms", v.coerceIn(5, 1000)).apply()

    var cushionMs: Int
        get() = sp.getInt("cushion_ms", 0)
        set(v) = sp.edit().putInt("cushion_ms", v.coerceIn(0, 3000)).apply()

    var maxLagMs: Int
        get() = sp.getInt("max_lag_ms", 700)
        set(v) = sp.edit().putInt("max_lag_ms", v.coerceIn(100, 10000)).apply()

    var padZeros: Boolean
        get() = sp.getBoolean("pad_zeros", false)
        set(v) = sp.edit().putBoolean("pad_zeros", v).apply()

    /** The notification permission is asked for once, not on every start. */
    var askedForNotifications: Boolean
        get() = sp.getBoolean("asked_notifications", false)
        set(v) = sp.edit().putBoolean("asked_notifications", v).apply()

    val width get() = SIZES[sizeIndex].first
    val height get() = SIZES[sizeIndex].second
    val fps get() = FRAME_RATES[fpsIndex]
    val bitrate get() = BITRATES_KBPS[bitrateIndex] * 1000

    /** The dongle's tuning values, in the form its protocol takes them. */
    fun tuning(): Map<String, String> = linkedMapOf(
        "max_wait_ms" to maxWaitMs.toString(),
        "cushion_ms" to cushionMs.toString(),
        "max_lag_ms" to maxLagMs.toString(),
        "pad" to if (padZeros) "zeros" else "filler",
    )

    companion object {
        /** 848x480 matches the head unit's picture area and the dongle's standby clip. */
        val SIZES = listOf(848 to 480, 1280 to 720, 640 to 360)
        val FRAME_RATES = listOf(30, 25, 24, 20, 15)
        val BITRATES_KBPS = listOf(1500, 2500, 4000, 6000)

        /** The dongle's address on its own access point. */
        const val DEFAULT_DONGLE_HOST = "192.168.77.1"
    }
}
