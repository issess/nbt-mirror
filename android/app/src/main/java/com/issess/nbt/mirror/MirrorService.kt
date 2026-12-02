package com.issess.nbt.mirror

import android.annotation.SuppressLint
import android.app.Activity
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.SystemClock
import com.issess.nbt.mirror.net.Discovery
import com.issess.nbt.mirror.net.DongleClient
import com.issess.nbt.mirror.net.WifiLink
import com.issess.nbt.mirror.video.ScreenEncoder

/**
 * Runs the mirroring while the app is in the background: captures and encodes
 * the screen and keeps the connection to the dongle.
 *
 * The order at start is prescribed by the platform: the user's consent comes
 * first (the activity gets it), then the service enters the foreground with
 * the mediaProjection type, and only then may the projection be obtained.
 */
class MirrorService : Service() {
    private class Beacon(val host: String, val port: Int, val seenMs: Long)

    private val main = Handler(Looper.getMainLooper())
    private lateinit var prefs: Prefs

    // Read by the encoder's and the client's threads.
    @Volatile private var encoder: ScreenEncoder? = null
    @Volatile private var client: DongleClient? = null
    private var discovery: Discovery? = null
    private var wifi: WifiLink? = null
    private var cpuLock: PowerManager.WakeLock? = null
    private var screenLock: PowerManager.WakeLock? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private var running = false

    @Volatile private var beacon: Beacon? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        prefs = Prefs(this)
        instance = this
    }

    override fun onDestroy() {
        shutDown()
        instance = null
        super.onDestroy()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_START -> {
                // Owed to the system for every startForegroundService call, even a repeated one.
                try {
                    startForeground(
                        NOTIFICATION_ID, buildNotification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION,
                    )
                } catch (e: RuntimeException) {
                    fail("foreground service: ${e.message}")
                    return START_NOT_STICKY
                }
                if (!running) begin(intent)
            }
            else -> {
                // Stop request. Also the way out of anything unexpected.
                shutDown()
                stopSelf()
            }
        }
        // A projection grant cannot be reused, so there is nothing to restart with.
        return START_NOT_STICKY
    }

    // @MX:NOTE: [AUTO] Runs after startForeground: the platform allows getMediaProjection only from a foreground
    // service of the mediaProjection type, and only with a consent result that has not been used before.
    // @MX:TODO: [AUTO] Not run on a phone yet.
    private fun begin(intent: Intent) {
        MirrorState.setError(null)
        val projection: MediaProjection
        try {
            val manager = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
            val data = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
            } else {
                @Suppress("DEPRECATION")
                intent.getParcelableExtra(EXTRA_RESULT_DATA)
            }
            val code = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED)
            projection = (if (data != null) manager.getMediaProjection(code, data) else null)
                ?: throw IllegalStateException("no screen capture permission")
        } catch (e: RuntimeException) {
            fail("screen capture: ${e.message}")
            return
        }
        running = true
        MirrorState.setPhase(MirrorState.Phase.SEARCHING, "")
        acquireLocks()

        val link = WifiLink(this, prefs.ssid, prefs.passphrase) { MirrorState.log(it) }
        wifi = link
        link.start()

        discovery = Discovery { host, port, _ ->
            beacon = Beacon(host, port, SystemClock.elapsedRealtime())
        }.also { it.start() }

        val dongle = DongleClient(::endpoints, ::helloSettings, clientListener)
        client = dongle
        dongle.start()

        val config = ScreenEncoder.Config(
            prefs.width, prefs.height, prefs.fps, prefs.bitrate, resources.displayMetrics.densityDpi,
        )
        val enc = ScreenEncoder(projection, config, encoderSink)
        encoder = enc
        try {
            enc.start()
        } catch (e: RuntimeException) {
            fail("video encoder: ${e.message}")
            return
        }
        MirrorState.log("capturing ${config.width}x${config.height} at ${config.fps} fps, ${config.bitrate / 1000} kbit/s")
    }

    private fun fail(message: String) {
        MirrorState.setError(message)
        MirrorState.log(message)
        shutDown()
        stopSelf()
    }

    /** Safe to call more than once. Main thread. */
    private fun shutDown() {
        running = false
        encoder?.stop()
        encoder = null

        // Closing the network side can take a moment when a connection attempt is in flight.
        val c = client
        val d = discovery
        client = null
        discovery = null
        if (c != null || d != null) {
            Thread({
                c?.stop()
                d?.stop()
            }, "mirror-teardown").start()
        }
        wifi?.stop()
        wifi = null
        releaseLocks()
        MirrorState.setPhase(MirrorState.Phase.IDLE, "")
        stopForeground(STOP_FOREGROUND_REMOVE)
    }

    // ---- dongle -------------------------------------------------------------

    /** Where the dongle may be, best guess first. Called on the client's thread. */
    private fun endpoints(): List<DongleClient.Endpoint> {
        val viaWifi = wifi?.network?.socketFactory
        val port = prefs.port
        val out = LinkedHashSet<DongleClient.Endpoint>()

        // Through the Wi-Fi network we hold when there is one; through the default
        // route as well, which is how a dongle on the phone's own hotspot is reached.
        fun both(host: String, p: Int) {
            if (viaWifi != null) out.add(DongleClient.Endpoint(host, p, viaWifi))
            out.add(DongleClient.Endpoint(host, p, null))
        }

        val manual = prefs.host
        if (manual.isNotEmpty()) {
            both(manual, port)
            return out.toList()
        }
        beacon?.let { if (SystemClock.elapsedRealtime() - it.seenMs < BEACON_FRESH_MS) both(it.host, it.port) }
        if (viaWifi != null) {
            wifi?.gateway?.let { out.add(DongleClient.Endpoint(it, port, viaWifi)) }
        }
        out.add(DongleClient.Endpoint(Prefs.DEFAULT_DONGLE_HOST, port, viaWifi))
        return out.toList()
    }

    private fun helloSettings(): Map<String, String> = linkedMapOf(
        "device" to "${Build.MANUFACTURER} ${Build.MODEL}",
        "width" to prefs.width.toString(),
        "height" to prefs.height.toString(),
        "fps" to prefs.fps.toString(),
        "bitrate" to prefs.bitrate.toString(),
    ) + prefs.tuning()

    private val clientListener = object : DongleClient.Listener {
        override fun onConnecting(endpoint: DongleClient.Endpoint) {
            MirrorState.setPhase(MirrorState.Phase.SEARCHING, "${endpoint.host}:${endpoint.port}")
        }

        override fun onConnected(endpoint: DongleClient.Endpoint) {
            MirrorState.setPhase(MirrorState.Phase.CONNECTED, "${endpoint.host}:${endpoint.port}")
            MirrorState.log("connected to ${endpoint.host}:${endpoint.port}")
        }

        override fun onDisconnected(reason: String) {
            MirrorState.setPhase(MirrorState.Phase.SEARCHING, "")
            MirrorState.log("connection lost: $reason")
        }

        override fun onKeyFrameNeeded() {
            encoder?.requestKeyFrame()
        }

        override fun onStatus(values: Map<String, String>) {
            val c = client ?: return
            MirrorState.setDongle(values, c.framesSent.get(), c.framesDropped.get())
        }

        override fun onLog(line: String) {
            MirrorState.log("dongle: ${line.trimEnd()}")
        }
    }

    private val encoderSink = object : ScreenEncoder.Sink {
        override fun onConfig(data: ByteArray) {
            client?.setConfig(data)
        }

        override fun onFrame(data: ByteArray, length: Int, key: Boolean, ptsUs: Long) {
            client?.sendVideo(data, 0, length, key, ptsUs)
        }

        override fun onStopped(error: String?) {
            main.post {
                if (!running) return@post
                if (error != null) {
                    fail(error)
                } else {
                    MirrorState.log("screen capture was stopped")
                    shutDown()
                    stopSelf()
                }
            }
        }
    }

    // ---- staying awake --------------------------------------------------------

    // No timeouts: the locks are held exactly as long as the foreground service mirrors.
    @SuppressLint("WakelockTimeout")
    private fun acquireLocks() {
        val power = getSystemService(Context.POWER_SERVICE) as PowerManager
        cpuLock = power.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "nbtmirror:cpu").apply { acquire() }
        if (prefs.keepScreenOn) {
            // A screen that is off shows nothing to capture. Deprecated in favour of a window
            // flag, but only this works while another app is in front.
            @Suppress("DEPRECATION")
            screenLock = power.newWakeLock(PowerManager.SCREEN_DIM_WAKE_LOCK, "nbtmirror:screen").apply { acquire() }
        }
        val wifiManager = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        wifiLock = wifiManager.createWifiLock(WifiManager.WIFI_MODE_FULL_LOW_LATENCY, "nbtmirror:wifi").apply {
            setReferenceCounted(false)
            acquire()
        }
    }

    private fun releaseLocks() {
        cpuLock?.let { if (it.isHeld) it.release() }
        screenLock?.let { if (it.isHeld) it.release() }
        wifiLock?.let { if (it.isHeld) it.release() }
        cpuLock = null
        screenLock = null
        wifiLock = null
    }

    // ---- notification -----------------------------------------------------------

    private fun buildNotification(): Notification {
        val manager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        manager.createNotificationChannel(
            NotificationChannel(CHANNEL_ID, getString(R.string.channel_name), NotificationManager.IMPORTANCE_LOW),
        )
        val open = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE,
        )
        val stop = PendingIntent.getService(
            this, 1, Intent(this, MirrorService::class.java).setAction(ACTION_STOP), PendingIntent.FLAG_IMMUTABLE,
        )
        return Notification.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_mirror)
            .setContentTitle(getString(R.string.notification_title))
            .setContentText(getString(R.string.notification_text))
            .setContentIntent(open)
            .setOngoing(true)
            .addAction(Notification.Action.Builder(null, getString(R.string.action_stop), stop).build())
            .build()
    }

    companion object {
        private const val ACTION_START = "com.issess.nbt.mirror.START"
        private const val ACTION_STOP = "com.issess.nbt.mirror.STOP"
        private const val EXTRA_RESULT_CODE = "result_code"
        private const val EXTRA_RESULT_DATA = "result_data"
        private const val CHANNEL_ID = "mirror"
        private const val NOTIFICATION_ID = 1
        private const val BEACON_FRESH_MS = 10_000L

        @Volatile private var instance: MirrorService? = null

        /** Starts mirroring with the result of the screen capture consent dialog. */
        fun start(context: Context, resultCode: Int, data: Intent) {
            context.startForegroundService(
                Intent(context, MirrorService::class.java)
                    .setAction(ACTION_START)
                    .putExtra(EXTRA_RESULT_CODE, resultCode)
                    .putExtra(EXTRA_RESULT_DATA, data),
            )
        }

        fun stop(context: Context) {
            if (instance != null) {
                context.startService(Intent(context, MirrorService::class.java).setAction(ACTION_STOP))
            }
        }

        /** Sends settings to the dongle. False when there is no connection to send them on. */
        fun control(values: Map<String, String>): Boolean {
            val c = instance?.client ?: return false
            if (!c.isConnected) return false
            c.sendControl(values)
            return true
        }
    }
}
