package com.swagstream.client

import android.view.Surface

/** All JNI entry points into libswagclient.so (cpp/jni/). */
object NativeBridge {
    @Volatile var loaded = false
        private set

    fun load() {
        if (!loaded) {
            System.loadLibrary("swagclient")
            loaded = true
        }
    }

    @JvmStatic external fun nativeBuildInfo(): String
    @JvmStatic external fun lastError(): String

    // ---- pairing (PROTOCOL §4) ----
    /** Sends PAIR_START, waits for PAIR_CHALLENGE (blocking, ~5 s max). Returns a handle or 0. */
    @JvmStatic external fun pairStart(address: String, port: Int, clientId: ByteArray, name: String): Long
    /** Runs CPace with the PIN. Returns "ok:<hostIdHex>:<pairKeyHex>" or "err:<reason>". Frees the handle. */
    @JvmStatic external fun pairFinish(handle: Long, pin: String): String
    @JvmStatic external fun pairCancel(handle: Long)

    // ---- session ----
    /** Handshake + CLIENT_CAPS; returns a session handle or 0 (see lastError). Blocking. */
    @JvmStatic external fun sessionConnect(
        address: String, port: Int, clientId: ByteArray, hostId: ByteArray, pairKey: ByteArray,
        caps: IntArray,
    ): Long
    @JvmStatic external fun sessionSetSurface(session: Long, surface: Surface?)
    @JvmStatic external fun sessionStart(session: Long): Boolean
    @JvmStatic external fun sessionStop(session: Long)
    /** One-line stats for the overlay (cheap, call <= 2 Hz). */
    @JvmStatic external fun sessionStatsLine(session: Long): String
    /** out = [state (0 connecting, 1 streaming, 2 reconnecting, 3 ended), ms since the last new frame, hdr active 0/1] */
    @JvmStatic external fun sessionState(session: Long, out: LongArray)
    @JvmStatic external fun sessionDumpCsv(session: Long, dir: String): Boolean

    // ---- input (PROTOCOL §8); every call sends immediately from the calling thread ----
    @JvmStatic external fun sendGamepad(
        session: Long, index: Int, padType: Int, buttons: Int,
        lx: Int, ly: Int, rx: Int, ry: Int, lt: Int, rt: Int, eventTimeNanos: Long,
    )
    @JvmStatic external fun sendMouse(session: Long, dx: Int, dy: Int, buttons: Int, wheelV: Int, wheelH: Int,
                                      absValid: Boolean, absX: Int, absY: Int, eventTimeNanos: Long)
    @JvmStatic external fun sendKeyboard(session: Long, linuxKey: Int, down: Boolean, eventTimeNanos: Long)
    /** contacts = [id, x, y, pressure] * n, x/y/pressure 0..65535 */
    @JvmStatic external fun sendTouch(session: Long, contacts: IntArray, count: Int, eventTimeNanos: Long)

    /** Ask the host to switch the running stream to HDR10 PQ (true) or SDR BT.709 (false) via REQUEST_CONFIG. */
    @JvmStatic external fun sessionRequestHdr(session: Long, hdr: Boolean)
    /** Live display volume (HDR tone-map target) -> CLIENT_CAPS update; no-op if unchanged. */
    /** swv_hdr_display_target_for(slider): [windowBrightness, sdrWhitePqNits, peakPqNits, overlayScaleSrgb, overlayScaleLinear, model] */
    @JvmStatic external fun hdrDisplayTarget(slider: Float): FloatArray?
    @JvmStatic external fun sessionSetDisplayLuminance(session: Long, sdrWhiteNits: Int, peakNits: Int, slider: Float)
    @JvmStatic external fun sessionSetDisplayVolume(session: Long, maxNits: Int, avgNits: Int, minMilliNits: Int)
    @JvmStatic external fun sessionSetLink(session: Long, rssiDbm: Int, linkMbps: Int)

    /** Set by the stream activity; called from the native session thread on host RUMBLE. */
    @Volatile var rumbleSink: ((pad: Int, low: Int, high: Int, durationMs: Int) -> Unit)? = null

    @JvmStatic fun onRumble(pad: Int, low: Int, high: Int, durationMs: Int) {
        rumbleSink?.invoke(pad, low, high, durationMs)
    }

    // ---- latency harness (03 §7.2) ----
    /** Inject a synthetic gamepad A toggle every [periodMs] (jittered) through the real input path; 0 stops. */
    @JvmStatic external fun harnessStart(session: Long, periodMs: Int, count: Int): Boolean
    @JvmStatic external fun harnessStop(session: Long)
}
