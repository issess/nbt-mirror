package com.issess.nbt.mirror.video

import android.graphics.SurfaceTexture
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.media.projection.MediaProjection
import android.opengl.EGL14
import android.opengl.EGLConfig
import android.opengl.EGLContext
import android.opengl.EGLDisplay
import android.opengl.EGLExt
import android.opengl.EGLSurface
import android.opengl.GLES11Ext
import android.opengl.GLES20
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.os.SystemClock
import android.view.Surface
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.FloatBuffer
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Captures the screen and encodes it as H.264 at a constant frame rate.
 *
 * The screen only produces frames when something on it changes, but the
 * stream that leaves here is a bare elementary stream without timestamps: the
 * player on the other end shows one frame per fixed interval. So the capture
 * does not feed the encoder directly. It lands in a texture, and a timer draws
 * that texture into the encoder's input surface once per frame interval,
 * repeating the last picture while nothing changes.
 */
class ScreenEncoder(
    private val projection: MediaProjection,
    private val config: Config,
    private val sink: Sink,
) {
    data class Config(val width: Int, val height: Int, val fps: Int, val bitrate: Int, val densityDpi: Int)

    /** Called on the encoder's threads. */
    interface Sink {
        /** Parameter sets (SPS, PPS) in Annex-B form. */
        fun onConfig(data: ByteArray)

        /** One access unit in Annex-B form: `length` bytes of `data`, valid only during the call. */
        fun onFrame(data: ByteArray, length: Int, key: Boolean, ptsUs: Long)

        /** Capture ended: the user or the system stopped it (error == null), or something failed. */
        fun onStopped(error: String?)
    }

    private val stopped = AtomicBoolean(false)
    private val mainHandler = Handler(Looper.getMainLooper())
    private val codecThread = HandlerThread("screen-codec")
    private val glThread = HandlerThread("screen-gl")
    private lateinit var glHandler: Handler

    @Volatile private var codec: MediaCodec? = null
    private var inputSurface: Surface? = null
    private var virtualDisplay: VirtualDisplay? = null
    private var scratch = ByteArray(256 * 1024)

    // GL thread only.
    private var eglDisplay: EGLDisplay = EGL14.EGL_NO_DISPLAY
    private var eglContext: EGLContext = EGL14.EGL_NO_CONTEXT
    private var eglSurface: EGLSurface = EGL14.EGL_NO_SURFACE
    private var texture = 0
    private var program = 0
    private var uTexMatrix = 0
    private var uTexture = 0
    private var aPosition = 0
    private var aTexCoord = 0
    private var surfaceTexture: SurfaceTexture? = null
    private var captureSurface: Surface? = null
    private val texMatrix = FloatArray(16)
    private var haveImage = false
    private var frameIndex = 0L
    private var gridStartMs = 0L

    private val projectionCallback = object : MediaProjection.Callback() {
        override fun onStop() {
            finish(null)
        }
    }

    // @MX:TODO: [AUTO] Not run on a phone yet: capture, the GL relay and the encoder settings need a real device.
    /** Throws when no usable H.264 encoder can be set up; call [stop] to clean up in that case too. */
    fun start() {
        codecThread.start()
        glThread.start()
        glHandler = Handler(glThread.looper)

        val c = createEncoder()
        codec = c
        inputSurface = c.createInputSurface()
        c.start()

        // The callback must be registered before the virtual display is created.
        projection.registerCallback(projectionCallback, mainHandler)
        glHandler.post {
            if (stopped.get()) return@post
            try {
                setUpGl()
                virtualDisplay = projection.createVirtualDisplay(
                    "nbtmirror", config.width, config.height, config.densityDpi,
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR, captureSurface, null, null,
                )
                gridStartMs = SystemClock.uptimeMillis()
                glHandler.post(tick)
            } catch (e: RuntimeException) {
                finish("capture setup: ${e.message}")
            }
        }
    }

    /** Asks the encoder to make the next frame a key frame. Callable from any thread. */
    fun requestKeyFrame() {
        try {
            codec?.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
        } catch (_: IllegalStateException) {
            // The encoder is being shut down.
        }
    }

    fun stop() {
        if (stopped.compareAndSet(false, true)) release()
    }

    /** Ends the capture from the inside. Whoever sets `stopped` first does the clean-up, once. */
    private fun finish(error: String?) {
        if (!stopped.compareAndSet(false, true)) return
        release()
        sink.onStopped(error)
    }

    // @MX:WARN: [AUTO] Runs on whichever thread ends the capture: main, the GL thread or the codec thread.
    // @MX:REASON: The order matters (GL relay, projection, encoder) and waiting for the own thread would deadlock.
    private fun release() {
        // First stop feeding the encoder, then stop the encoder.
        if (Looper.myLooper() == glThread.looper) {
            tearDownGl() // called from the render loop itself; waiting for it would deadlock
        } else if (glThread.isAlive) {
            val glDone = CountDownLatch(1)
            val posted = glHandler.post {
                tearDownGl()
                glDone.countDown()
            }
            if (posted) glDone.await(2, TimeUnit.SECONDS)
        }
        glThread.quitSafely()

        try {
            projection.unregisterCallback(projectionCallback)
            projection.stop()
        } catch (_: RuntimeException) {
        }
        val c = codec
        codec = null
        try {
            c?.stop()
        } catch (_: IllegalStateException) {
        }
        c?.release()
        inputSurface?.release()
        inputSurface = null
        codecThread.quitSafely()
    }

    // ---- encoder ----------------------------------------------------------

    private fun createEncoder(): MediaCodec {
        var lastError: Exception? = null
        // Strictest wish first. Baseline profile has no B-frames, which the player needs.
        for (attempt in 0 until 3) {
            val c = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
            try {
                val caps = c.codecInfo.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_AVC)
                val cbr = attempt < 2 &&
                    caps.encoderCapabilities.isBitrateModeSupported(MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)
                c.setCallback(codecCallback, Handler(codecThread.looper))
                c.configure(buildFormat(withProfile = attempt == 0, cbr = cbr), null, null, 0)
                return c
            } catch (e: Exception) {
                lastError = e
                c.release()
            }
        }
        throw IllegalStateException("no usable H.264 encoder: ${lastError?.message}", lastError)
    }

    private fun buildFormat(withProfile: Boolean, cbr: Boolean): MediaFormat =
        MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, config.width, config.height).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
            setInteger(MediaFormat.KEY_BIT_RATE, config.bitrate)
            setInteger(MediaFormat.KEY_FRAME_RATE, config.fps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
            setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
            // Every key frame carries its own SPS and PPS, so playback can start at any of them.
            setInteger(MediaFormat.KEY_PREPEND_HEADER_TO_SYNC_FRAMES, 1)
            setInteger(MediaFormat.KEY_PRIORITY, 0) // real time
            setInteger(MediaFormat.KEY_LATENCY, 1)
            setInteger(
                MediaFormat.KEY_BITRATE_MODE,
                if (cbr) MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR
                else MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR,
            )
            if (withProfile) {
                setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline)
                setInteger(MediaFormat.KEY_LEVEL, MediaCodecInfo.CodecProfileLevel.AVCLevel31)
            }
        }

    private val codecCallback = object : MediaCodec.Callback() {
        override fun onInputBufferAvailable(codec: MediaCodec, index: Int) {
            // Input arrives through the surface.
        }

        override fun onOutputBufferAvailable(codec: MediaCodec, index: Int, info: MediaCodec.BufferInfo) {
            try {
                val buf: ByteBuffer? = codec.getOutputBuffer(index)
                if (buf != null && info.size > 0) {
                    if (scratch.size < info.size) scratch = ByteArray(info.size * 3 / 2)
                    buf.position(info.offset)
                    buf.limit(info.offset + info.size)
                    buf.get(scratch, 0, info.size)
                    if (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0) {
                        sink.onConfig(scratch.copyOf(info.size))
                    } else {
                        val key = info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
                        sink.onFrame(scratch, info.size, key, info.presentationTimeUs)
                    }
                }
                codec.releaseOutputBuffer(index, false)
            } catch (_: IllegalStateException) {
                // The encoder was stopped while this callback was in flight.
            }
        }

        override fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat) {
            // Some encoders announce the parameter sets only here.
            val sps = format.getByteBuffer("csd-0") ?: return
            val pps = format.getByteBuffer("csd-1") ?: return
            val out = ByteArray(sps.remaining() + pps.remaining())
            val spsLen = sps.remaining()
            sps.duplicate().get(out, 0, spsLen)
            pps.duplicate().get(out, spsLen, pps.remaining())
            sink.onConfig(out)
        }

        override fun onError(codec: MediaCodec, e: MediaCodec.CodecException) {
            finish("encoder: ${e.diagnosticInfo}")
        }
    }

    // ---- constant frame rate relay (GL thread) -----------------------------

    private val tick = object : Runnable {
        override fun run() {
            if (stopped.get()) return
            try {
                drawFrame()
            } catch (e: RuntimeException) {
                finish("render: ${e.message}")
                return
            }
            frameIndex++
            val now = SystemClock.uptimeMillis()
            var next = gridStartMs + frameIndex * 1000L / config.fps
            if (next < now - LATE_LIMIT_MS) {
                // Starved for a while. Frames made in a burst would be played back late
                // forever, so drop the missed slots and continue from now.
                gridStartMs = now - frameIndex * 1000L / config.fps
                next = now
            }
            glHandler.postAtTime(this, next)
        }
    }

    private fun drawFrame() {
        val st = surfaceTexture ?: return
        st.updateTexImage() // latches the newest captured frame, if there is a new one
        GLES20.glViewport(0, 0, config.width, config.height)
        GLES20.glClearColor(0f, 0f, 0f, 1f)
        GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT)
        if (haveImage) {
            st.getTransformMatrix(texMatrix)
            GLES20.glUseProgram(program)
            GLES20.glActiveTexture(GLES20.GL_TEXTURE0)
            GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, texture)
            GLES20.glUniformMatrix4fv(uTexMatrix, 1, false, texMatrix, 0)
            GLES20.glUniform1i(uTexture, 0)
            GLES20.glEnableVertexAttribArray(aPosition)
            GLES20.glVertexAttribPointer(aPosition, 2, GLES20.GL_FLOAT, false, 0, QUAD_POSITIONS)
            GLES20.glEnableVertexAttribArray(aTexCoord)
            GLES20.glVertexAttribPointer(aTexCoord, 2, GLES20.GL_FLOAT, false, 0, QUAD_TEX_COORDS)
            GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4)
        }
        // Evenly spaced timestamps: the encoder's rate control sees exactly the nominal rate.
        EGLExt.eglPresentationTimeANDROID(eglDisplay, eglSurface, frameIndex * 1_000_000_000L / config.fps)
        if (!EGL14.eglSwapBuffers(eglDisplay, eglSurface)) {
            throw IllegalStateException("eglSwapBuffers failed: 0x${Integer.toHexString(EGL14.eglGetError())}")
        }
    }

    private fun setUpGl() {
        eglDisplay = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY)
        val version = IntArray(2)
        check(EGL14.eglInitialize(eglDisplay, version, 0, version, 1)) { "eglInitialize failed" }

        val attribs = intArrayOf(
            EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8, EGL14.EGL_ALPHA_SIZE, 8,
            EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
            EGLExt.EGL_RECORDABLE_ANDROID, 1,
            EGL14.EGL_NONE,
        )
        val configs = arrayOfNulls<EGLConfig>(1)
        val count = IntArray(1)
        check(EGL14.eglChooseConfig(eglDisplay, attribs, 0, configs, 0, 1, count, 0) && count[0] > 0) {
            "no EGL configuration for video encoding"
        }
        eglContext = EGL14.eglCreateContext(
            eglDisplay, configs[0], EGL14.EGL_NO_CONTEXT,
            intArrayOf(EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE), 0,
        )
        check(eglContext != EGL14.EGL_NO_CONTEXT) { "eglCreateContext failed" }
        eglSurface = EGL14.eglCreateWindowSurface(
            eglDisplay, configs[0], inputSurface, intArrayOf(EGL14.EGL_NONE), 0,
        )
        check(eglSurface != EGL14.EGL_NO_SURFACE) { "eglCreateWindowSurface failed" }
        check(EGL14.eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext)) { "eglMakeCurrent failed" }

        program = buildProgram()
        uTexMatrix = GLES20.glGetUniformLocation(program, "uTexMatrix")
        uTexture = GLES20.glGetUniformLocation(program, "sTexture")
        aPosition = GLES20.glGetAttribLocation(program, "aPosition")
        aTexCoord = GLES20.glGetAttribLocation(program, "aTexCoord")
        val ids = IntArray(1)
        GLES20.glGenTextures(1, ids, 0)
        texture = ids[0]
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, texture)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE)

        val st = SurfaceTexture(texture)
        st.setDefaultBufferSize(config.width, config.height)
        st.setOnFrameAvailableListener({ haveImage = true }, glHandler)
        surfaceTexture = st
        captureSurface = Surface(st)
    }

    private fun tearDownGl() {
        glHandler.removeCallbacks(tick)
        virtualDisplay?.release()
        virtualDisplay = null
        captureSurface?.release()
        captureSurface = null
        surfaceTexture?.release()
        surfaceTexture = null
        if (eglDisplay != EGL14.EGL_NO_DISPLAY) {
            EGL14.eglMakeCurrent(eglDisplay, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT)
            if (eglSurface != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(eglDisplay, eglSurface)
            if (eglContext != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(eglDisplay, eglContext)
            EGL14.eglTerminate(eglDisplay)
        }
        eglDisplay = EGL14.EGL_NO_DISPLAY
        eglContext = EGL14.EGL_NO_CONTEXT
        eglSurface = EGL14.EGL_NO_SURFACE
    }

    private fun buildProgram(): Int {
        fun compile(type: Int, source: String): Int {
            val shader = GLES20.glCreateShader(type)
            GLES20.glShaderSource(shader, source)
            GLES20.glCompileShader(shader)
            val ok = IntArray(1)
            GLES20.glGetShaderiv(shader, GLES20.GL_COMPILE_STATUS, ok, 0)
            check(ok[0] != 0) { "shader: ${GLES20.glGetShaderInfoLog(shader)}" }
            return shader
        }
        val p = GLES20.glCreateProgram()
        GLES20.glAttachShader(p, compile(GLES20.GL_VERTEX_SHADER, VERTEX_SHADER))
        GLES20.glAttachShader(p, compile(GLES20.GL_FRAGMENT_SHADER, FRAGMENT_SHADER))
        GLES20.glLinkProgram(p)
        val ok = IntArray(1)
        GLES20.glGetProgramiv(p, GLES20.GL_LINK_STATUS, ok, 0)
        check(ok[0] != 0) { "program: ${GLES20.glGetProgramInfoLog(p)}" }
        return p
    }

    private companion object {
        /** Being this late means the thread was starved, not merely jittery. */
        const val LATE_LIMIT_MS = 100L

        val VERTEX_SHADER = """
            attribute vec4 aPosition;
            attribute vec4 aTexCoord;
            uniform mat4 uTexMatrix;
            varying vec2 vTexCoord;
            void main() {
                gl_Position = aPosition;
                vTexCoord = (uTexMatrix * aTexCoord).xy;
            }
        """.trimIndent()

        // The directive has to be the first thing in the source, hence trimIndent.
        val FRAGMENT_SHADER = """
            #extension GL_OES_EGL_image_external : require
            precision mediump float;
            varying vec2 vTexCoord;
            uniform samplerExternalOES sTexture;
            void main() {
                gl_FragColor = texture2D(sTexture, vTexCoord);
            }
        """.trimIndent()

        fun floats(vararg v: Float): FloatBuffer =
            ByteBuffer.allocateDirect(v.size * 4).order(ByteOrder.nativeOrder()).asFloatBuffer().apply {
                put(v)
                position(0)
            }

        val QUAD_POSITIONS: FloatBuffer = floats(-1f, -1f, 1f, -1f, -1f, 1f, 1f, 1f)
        val QUAD_TEX_COORDS: FloatBuffer = floats(0f, 0f, 1f, 0f, 0f, 1f, 1f, 1f)
    }
}
