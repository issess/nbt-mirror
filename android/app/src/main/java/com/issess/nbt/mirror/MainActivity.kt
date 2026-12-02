package com.issess.nbt.mirror

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.os.SystemClock
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.Spinner
import android.widget.TextView
import android.widget.Toast

/** The one screen: start and stop, where the dongle is, and the settings worth changing in the car. */
class MainActivity : Activity() {
    private lateinit var prefs: Prefs
    private lateinit var status: TextView
    private lateinit var detail: TextView
    private lateinit var toggle: Button
    private lateinit var ssid: EditText
    private lateinit var passphrase: EditText
    private lateinit var host: EditText
    private lateinit var size: Spinner
    private lateinit var fps: Spinner
    private lateinit var bitrate: Spinner
    private lateinit var keepScreenOn: CheckBox
    private lateinit var maxWait: EditText
    private lateinit var cushion: EditText
    private lateinit var maxLag: EditText
    private lateinit var padZeros: CheckBox
    private lateinit var catchUp: Button
    private lateinit var log: TextView

    private val rate = ReadRate()
    private val onChange: () -> Unit = { refresh() }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        prefs = Prefs(this)

        status = findViewById(R.id.status)
        detail = findViewById(R.id.detail)
        toggle = findViewById(R.id.toggle)
        ssid = findViewById(R.id.ssid)
        passphrase = findViewById(R.id.passphrase)
        host = findViewById(R.id.host)
        size = findViewById(R.id.size)
        fps = findViewById(R.id.fps)
        bitrate = findViewById(R.id.bitrate)
        keepScreenOn = findViewById(R.id.keep_screen_on)
        maxWait = findViewById(R.id.max_wait)
        cushion = findViewById(R.id.cushion)
        maxLag = findViewById(R.id.max_lag)
        padZeros = findViewById(R.id.pad_zeros)
        catchUp = findViewById(R.id.catch_up)
        log = findViewById(R.id.log)

        fill(size, Prefs.SIZES.map { "${it.first} x ${it.second}" })
        fill(fps, Prefs.FRAME_RATES.map { getString(R.string.value_fps, it) })
        fill(bitrate, Prefs.BITRATES_KBPS.map { getString(R.string.value_kbps, it) })
        if (savedInstanceState == null) showSettings()

        toggle.setOnClickListener { if (MirrorState.isRunning) MirrorService.stop(this) else requestStart() }
        findViewById<Button>(R.id.apply).setOnClickListener { applyTuning() }
        catchUp.setOnClickListener {
            val sent = MirrorService.control(mapOf("drain_ms" to CATCH_UP_MS.toString()))
            toast(if (sent) R.string.toast_catching_up else R.string.toast_not_connected)
        }
    }

    override fun onStart() {
        super.onStart()
        MirrorState.addListener(onChange)
        refresh()
    }

    override fun onStop() {
        MirrorState.removeListener(onChange)
        saveSettings()
        super.onStop()
    }

    // ---- starting -----------------------------------------------------------

    private fun requestStart() {
        saveSettings()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED &&
            !prefs.askedForNotifications
        ) {
            // Asked once. Mirroring works without it; only the notification with its stop button is hidden.
            prefs.askedForNotifications = true
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), REQUEST_NOTIFICATIONS)
            return
        }
        askForCapture()
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == REQUEST_NOTIFICATIONS) askForCapture()
    }

    private fun askForCapture() {
        val manager = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        startActivityForResult(manager.createScreenCaptureIntent(), REQUEST_CAPTURE)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != REQUEST_CAPTURE) return
        if (resultCode == RESULT_OK && data != null) {
            MirrorService.start(this, resultCode, data)
        } else {
            toast(R.string.toast_capture_denied)
        }
    }

    // ---- settings -------------------------------------------------------------

    private fun fill(spinner: Spinner, items: List<String>) {
        spinner.adapter = ArrayAdapter(this, android.R.layout.simple_spinner_item, items).apply {
            setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item)
        }
    }

    private fun showSettings() {
        ssid.setText(prefs.ssid)
        passphrase.setText(prefs.passphrase)
        host.setText(prefs.host)
        size.setSelection(prefs.sizeIndex)
        fps.setSelection(prefs.fpsIndex)
        bitrate.setSelection(prefs.bitrateIndex)
        keepScreenOn.isChecked = prefs.keepScreenOn
        maxWait.setText(prefs.maxWaitMs.toString())
        cushion.setText(prefs.cushionMs.toString())
        maxLag.setText(prefs.maxLagMs.toString())
        padZeros.isChecked = prefs.padZeros
    }

    private fun saveSettings() {
        prefs.ssid = ssid.text.toString()
        prefs.passphrase = passphrase.text.toString()
        prefs.host = host.text.toString()
        prefs.sizeIndex = size.selectedItemPosition.coerceAtLeast(0)
        prefs.fpsIndex = fps.selectedItemPosition.coerceAtLeast(0)
        prefs.bitrateIndex = bitrate.selectedItemPosition.coerceAtLeast(0)
        prefs.keepScreenOn = keepScreenOn.isChecked
        maxWait.text.toString().toIntOrNull()?.let { prefs.maxWaitMs = it }
        cushion.text.toString().toIntOrNull()?.let { prefs.cushionMs = it }
        maxLag.text.toString().toIntOrNull()?.let { prefs.maxLagMs = it }
        prefs.padZeros = padZeros.isChecked
    }

    private fun applyTuning() {
        saveSettings()
        // Show what was actually stored: out-of-range input is clamped.
        maxWait.setText(prefs.maxWaitMs.toString())
        cushion.setText(prefs.cushionMs.toString())
        maxLag.setText(prefs.maxLagMs.toString())
        val sent = MirrorService.control(prefs.tuning())
        toast(if (sent) R.string.toast_applied else R.string.toast_saved)
    }

    // ---- status ---------------------------------------------------------------

    private fun refresh() {
        val phase = MirrorState.phase
        val running = phase != MirrorState.Phase.IDLE
        toggle.setText(if (running) R.string.action_stop else R.string.action_start)
        status.text = when (phase) {
            MirrorState.Phase.IDLE -> getString(R.string.status_idle)
            MirrorState.Phase.SEARCHING ->
                if (MirrorState.endpoint.isEmpty()) getString(R.string.status_searching)
                else getString(R.string.status_connecting, MirrorState.endpoint)
            MirrorState.Phase.CONNECTED -> getString(R.string.status_connected, MirrorState.endpoint)
        }
        detail.text = describe(phase)
        log.text = MirrorState.logText()

        // These take effect when the capture starts, so they are fixed while it runs.
        for (v in listOf(ssid, passphrase, host, size, fps, bitrate, keepScreenOn)) v.isEnabled = !running
        catchUp.isEnabled = phase == MirrorState.Phase.CONNECTED
    }

    private fun describe(phase: MirrorState.Phase): String {
        val lines = ArrayList<String>()
        MirrorState.lastError?.let { lines.add(getString(R.string.detail_error, it)) }
        val d = MirrorState.dongle
        if (phase != MirrorState.Phase.CONNECTED || d.isEmpty()) {
            if (phase == MirrorState.Phase.IDLE) rate.reset()
            return lines.joinToString("\n")
        }

        d["usb"]?.let {
            lines.add(
                getString(
                    when (it) {
                        "configured" -> R.string.detail_usb_configured
                        "suspended" -> R.string.detail_usb_suspended
                        else -> R.string.detail_usb_waiting
                    },
                ),
            )
        }
        val reads = d["reads"]?.toLongOrNull() ?: 0
        val off = d["off"]?.toLongOrNull() ?: 0
        val fileSize = d["size"]?.toLongOrNull() ?: 0
        rate.update(reads, off, SystemClock.elapsedRealtime())
        if (rate.reading && fileSize > 0) {
            val percent = (off * 100 / fileSize).toInt()
            val minutes = rate.minutesLeft(fileSize - off)
            lines.add(
                if (minutes >= 0) getString(R.string.detail_playing_left, d["file"] ?: "", percent, minutes)
                else getString(R.string.detail_playing, d["file"] ?: "", percent),
            )
            lines.add(
                getString(if (d["src"] == "phone") R.string.detail_source_phone else R.string.detail_source_standby),
            )
        } else {
            lines.add(getString(R.string.detail_not_playing))
        }
        lines.add(
            getString(
                R.string.detail_counters,
                MirrorState.framesSent, MirrorState.framesDropped, d["delay_ms"] ?: "?", d["resyncs"] ?: "0",
            ),
        )
        return lines.joinToString("\n")
    }

    private fun toast(text: Int) = Toast.makeText(this, text, Toast.LENGTH_SHORT).show()

    private companion object {
        const val REQUEST_CAPTURE = 1
        const val REQUEST_NOTIFICATIONS = 2

        /** Long enough for the player to use up what it has buffered. */
        const val CATCH_UP_MS = 1500
    }
}
