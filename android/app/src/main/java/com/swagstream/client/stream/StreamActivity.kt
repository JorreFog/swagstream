package com.swagstream.client.stream

import android.content.Context
import android.graphics.Color
import android.net.wifi.WifiManager
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import kotlin.math.roundToInt
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.TextView
import androidx.activity.ComponentActivity
import androidx.compose.ui.platform.ComposeView
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.swagstream.client.NativeBridge
import com.swagstream.client.data.ClientIdentity
import com.swagstream.client.data.StreamSettings
import com.swagstream.client.data.TouchMode
import com.swagstream.client.data.hexToBytes
import com.swagstream.client.ui.SwagTheme
import kotlin.random.Random

/**
 * The stream: one full-screen SurfaceView (kept a HWC overlay layer, 02 §5 #3), immersive landscape.
 * OLED rule: keep-screen-on only while frames flow and the user is active; idle -> dim -> allow sleep;
 * the in-stream menu auto-hides; the stats line is optional, dim, updated at 1 Hz and pixel-shifted every minute.
 */
class StreamActivity : ComponentActivity(), SurfaceHolder.Callback {
    companion object {
        const val TAG = "swagstream"
        const val EXTRA_ADDRESS = "address"
        const val EXTRA_PORT = "port"
        const val EXTRA_NAME = "name"
        const val EXTRA_PAIR_KEY = "pair_key"
        const val EXTRA_HOST_ID = "host_id"
        /** latency harness: inject synthetic input every N ms (03 §7.2), N = 0 disables */
        const val EXTRA_HARNESS_PERIOD_MS = "harness_period_ms"
        const val EXTRA_HARNESS_COUNT = "harness_count"
        const val MENU_AUTOHIDE_MS = 8_000L
    }

    @Volatile private var session = 0L
    private lateinit var settings: StreamSettings
    private lateinit var surfaceView: SurfaceView
    private lateinit var dimView: View
    private lateinit var statsView: TextView
    private lateinit var menuView: ComposeView
    private val ui = Handler(Looper.getMainLooper())
    private val pads = GamepadMapper()
    private val touch = TouchMapper { session }
    private var wifiLL: WifiManager.WifiLock? = null
    private var wifiHP: WifiManager.WifiLock? = null
    private var lastLocalInput = SystemClock.uptimeMillis()
    private var state = 0L
    private var msSinceFrameChange = 0L
    private var dimmed = false
    private var keepOn = false
    private var connectThread: Thread? = null
    private var surface: Surface? = null
    private var harnessPeriod = 0
    private var harnessCount = 0
    private var menuOpen = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        settings = StreamSettings.load(this)
        harnessPeriod = intent.getIntExtra(EXTRA_HARNESS_PERIOD_MS, 0)
        harnessCount = intent.getIntExtra(EXTRA_HARNESS_COUNT, 300)
        touch.mode = settings.touchMode

        WindowCompat.setDecorFitsSystemWindows(window, false)
        window.attributes = window.attributes.apply {
            layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            preferMinimalPostProcessing = true
        }
        val root = FrameLayout(this).apply { setBackgroundColor(Color.BLACK) }
        surfaceView = SurfaceView(this).apply {
            holder.addCallback(this@StreamActivity)
            isFocusable = true; isFocusableInTouchMode = true
            defaultFocusHighlightEnabled = false
        }
        root.addView(surfaceView, FrameLayout.LayoutParams(-1, -1))
        dimView = View(this).apply { setBackgroundColor(Color.BLACK); alpha = 0f; visibility = View.GONE }
        root.addView(dimView, FrameLayout.LayoutParams(-1, -1))
        statsView = TextView(this).apply {
            // dim grey on a translucent black pill: readable on bright frames, never bright itself (OLED rule)
            setTextColor(0x99A0A8B4.toInt()); textSize = 11f
            setBackgroundColor(0x99000000.toInt()); setPadding(12, 4, 12, 4)
            visibility = if (settings.stats) View.VISIBLE else View.GONE
        }
        root.addView(statsView, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.START).apply { setMargins(24, 16, 0, 0) })
        menuView = ComposeView(this).apply { visibility = View.GONE }
        root.addView(menuView, FrameLayout.LayoutParams(-1, -1))
        setContentView(root)
        hideSystemUi()

        surfaceView.requestFocus()
        surfaceView.setOnTouchListener { _, ev -> localInput(); touch.onTouch(ev) }
        surfaceView.setOnCapturedPointerListener { _, ev -> localInput(); touch.onCapturedPointer(ev) }
        surfaceView.addOnLayoutChangeListener { v, _, _, _, _, _, _, _, _ -> touch.setViewSize(v.width, v.height) }

        NativeBridge.rumbleSink = { pad, low, high, ms -> rumble(pad, low, high, ms) }
        brightnessWatcher = DisplayVolume.Watcher(this, ui) { b ->
            updateHdrBoost()
            val s = session
            if (s != 0L) DisplayVolume.effective(display, b).let { v ->
                NativeBridge.sessionSetDisplayVolume(s, v.maxNits, v.avgNits, v.minMilliNits)
            }
        }.also { it.start() }
        connect()
        ui.post(tick)
    }

    private fun hideSystemUi() {
        val c = WindowInsetsControllerCompat(window, window.decorView)
        c.hide(WindowInsetsCompat.Type.systemBars())
        c.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            hideSystemUi()
            // unbuffered dispatch: no vsync batching of pad/touch/mouse events (02 §8.2)
            surfaceView.requestUnbufferedDispatch(
                InputDevice.SOURCE_JOYSTICK or InputDevice.SOURCE_GAMEPAD or InputDevice.SOURCE_TOUCHSCREEN or
                    InputDevice.SOURCE_MOUSE or InputDevice.SOURCE_KEYBOARD
            )
            if (hasExternalMouse()) surfaceView.requestPointerCapture()
        }
    }

    private fun hasExternalMouse() = InputDevice.getDeviceIds().any { id ->
        InputDevice.getDevice(id)?.let { !it.isVirtual && it.supportsSource(InputDevice.SOURCE_MOUSE) && it.isExternal } == true
    }

    // ---------------- session ----------------

    private fun connect() {
        val addr = intent.getStringExtra(EXTRA_ADDRESS) ?: return finish()
        val port = intent.getIntExtra(EXTRA_PORT, 9900)
        // adb/harness starts may omit the key: use the paired host saved for this address
        val saved = com.swagstream.client.data.HostStore(this).load().firstOrNull { it.address == addr && it.paired }
        val key = intent.getStringExtra(EXTRA_PAIR_KEY).orEmpty().ifEmpty { saved?.pairKey.orEmpty() }
        val hostId = intent.getStringExtra(EXTRA_HOST_ID).orEmpty().ifEmpty { saved?.hostId.orEmpty() }
        val m = windowManager.currentWindowMetrics.bounds
        val hdrCaps = display?.hdrCapabilities
        val types = hdrCaps?.supportedHdrTypes ?: intArrayOf()
        val panelHdr10 = android.view.Display.HdrCapabilities.HDR_TYPE_HDR10 in types
        val panelHlg = android.view.Display.HdrCapabilities.HDR_TYPE_HLG in types
        // scripted runs: --es hdr auto|on|off overrides the saved setting for this session
        intent.getStringExtra("hdr")?.let { x -> com.swagstream.client.data.HdrMode.entries.firstOrNull { it.name.equals(x, true) } }
            ?.let { settings = settings.copy(hdrMode = it) }
        val wantHdr = when (settings.hdrMode) {
            com.swagstream.client.data.HdrMode.AUTO -> panelHdr10
            com.swagstream.client.data.HdrMode.ON -> true
            com.swagstream.client.data.HdrMode.OFF -> false
        }
        // PROTOCOL caps.hdr: bit0 HDR10 PQ, bit1 HLG (only what the panel can show; ON forces PQ)
        val hdrBits = if (!wantHdr) 0 else (if (panelHdr10 || settings.hdrMode == com.swagstream.client.data.HdrMode.ON) 1 else 0) or (if (panelHlg) 2 else 0)
        Log.i(TAG, "display HDR types=${types.joinToString()} max=${hdrCaps?.desiredMaxLuminance} avg=${hdrCaps?.desiredMaxAverageLuminance} min=${hdrCaps?.desiredMinLuminance} mode=${settings.hdrMode} -> caps.hdr=$hdrBits")
        DisplayVolume.linearTest = intent.getBooleanExtra("volume_test", false)
        val vol0 = DisplayVolume.effective(display, DisplayVolume.brightness(this))
        val caps = intArrayOf(
            maxOf(m.width(), m.height()), minOf(m.width(), m.height()),
            ((display?.refreshRate ?: 120f) * 1000f).toInt(),
            settings.resolution.width, settings.resolution.height, settings.fps * 1000,
            if (settings.codec.name == "AV1") 2 else 1, if (settings.tenBit || hdrBits != 0) 10 else 8,
            settings.bitrateKbps,
            hdrBits,
            vol0.maxNits,
            vol0.minMilliNits,
            if (settings.audio) 2 else 0,
            vol0.avgNits,
            settings.hdrMode.ordinal,            // HdrPref: 0 Auto, 1 On, 2 Off
            *panelPrimaries(),                   // R,G,B,W x/y in 0.00002 units, 0 = unknown
        )
        connectThread = Thread({
            val s = NativeBridge.sessionConnect(addr, port, ClientIdentity.id(this),
                if (hostId.length == 32) hostId.hexToBytes() else ByteArray(16),
                if (key.length == 64) key.hexToBytes() else ByteArray(0), caps)
            if (s == 0L) {
                val err = NativeBridge.lastError()
                // HELLO_REJECT (the host does not know this client / key): say so in the host list, don't just fail
                val rejected = err.contains("not paired", true) || err.contains("rejected", true)
                if (rejected) com.swagstream.client.data.HostIssues.set(this, addr, port, com.swagstream.client.data.HostIssues.REJECTED)
                val shown = if (rejected) "${com.swagstream.client.data.HostIssues.REJECTED}\n($err)" else "Could not connect: $err"
                ui.post { Log.w(TAG, "connect failed: $err"); statsView.visibility = View.VISIBLE; statsView.text = shown; ui.postDelayed({ finish() }, 4000) }
                return@Thread
            }
            session = s
            com.swagstream.client.data.HostIssues.clear(this, addr, port)
            ui.post {
                surface?.let { NativeBridge.sessionSetSurface(s, it) }
                NativeBridge.sessionStart(s)
                if (harnessPeriod > 0) {
                    NativeBridge.harnessStart(s, harnessPeriod, harnessCount)
                    harnessEndAt = android.os.SystemClock.uptimeMillis() + harnessPeriod.toLong() * harnessCount + 1500
                }
            }
        }, "swag-connect").apply { start() }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        surface = holder.surface
        // keep the panel at the stream rate (02 §5 #8)
        runCatching { holder.surface.setFrameRate(settings.fps.toFloat(), Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE, Surface.CHANGE_FRAME_RATE_ALWAYS) }
        if (session != 0L) NativeBridge.sessionSetSurface(session, holder.surface)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        touch.setViewSize(width, height)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        surface = null
        if (session != 0L) NativeBridge.sessionSetSurface(session, null)
    }

    override fun onResume() {
        super.onResume()
        paused = false; updateHdrBoost()
        acquireWifiLocks()
    }

    private var csvDumped = false
    private var harnessEndAt = Long.MAX_VALUE

    override fun onPause() {
        super.onPause()
        // dump harness CSVs while the video session still exists (the surface goes away right after onPause)
        val s = session
        // (onPause also fires during start-up, e.g. keyguard dismissal: only dump a harness that actually ran)
        if (s != 0L && harnessPeriod > 0 && !csvDumped && harnessEndAt != Long.MAX_VALUE &&
            (isFinishing || android.os.SystemClock.uptimeMillis() > harnessEndAt - harnessPeriod.toLong() * harnessCount + 3000)) {
            csvDumped = true; NativeBridge.harnessStop(s); dumpCsv(s)
        }
        releaseWifiLocks()
        setKeepOn(false)
        paused = true; updateHdrBoost()
    }

    override fun onStop() {
        super.onStop()
        // A stream in the background is pointless and would keep the host busy: end it.
        if (!isChangingConfigurations) finish()
    }

    private var brightnessWatcher: DisplayVolume.Watcher? = null

    override fun onDestroy() {
        brightnessWatcher?.stop()
        NativeBridge.rumbleSink = null
        ui.removeCallbacksAndMessages(null)
        connectThread?.join(100)
        val s = session
        session = 0L
        if (s != 0L) {
            if (harnessPeriod > 0 && !csvDumped) dumpCsv(s)
            NativeBridge.sessionStop(s)
        }
        super.onDestroy()
    }

    private fun dumpCsv(s: Long) {
        val dir = getExternalFilesDir("latency") ?: return
        val ok = NativeBridge.sessionDumpCsv(s, dir.absolutePath)
        Log.i(TAG, "harness CSV in ${dir.absolutePath}: $ok")
    }

    @Suppress("DEPRECATION")
    private fun acquireWifiLocks() {
        val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        if (wifiLL == null) wifiLL = wm.createWifiLock(WifiManager.WIFI_MODE_FULL_LOW_LATENCY, "swag:ll").apply { setReferenceCounted(false) }
        if (wifiHP == null) wifiHP = wm.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "swag:hp").apply { setReferenceCounted(false) }
        wifiLL?.acquire(); wifiHP?.acquire()
        Log.i(TAG, "wifi locks: ll=${wifiLL?.isHeld} hp=${wifiHP?.isHeld}")
    }

    private fun releaseWifiLocks() {
        wifiLL?.takeIf { it.isHeld }?.release(); wifiHP?.takeIf { it.isHeld }?.release()
    }

    /** Panel gamut from the preferred wide-gamut colour space (Display P3 on the Odin), PROTOCOL Chromaticities order. */
    private fun panelPrimaries(): IntArray {
        val cs = display?.preferredWideGamutColorSpace as? android.graphics.ColorSpace.Rgb ?: return IntArray(8)
        val p = cs.getPrimaries(FloatArray(6)); val w = cs.getWhitePoint(FloatArray(2))
        return (p.toList() + w.toList()).map { (it / 0.00002f).toInt().coerceIn(0, 50000) }.toIntArray()
    }

    @Suppress("DEPRECATION")
    private fun wifiInfo(): Pair<Int, Int>? {
        val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        val ci = wm.connectionInfo ?: return null
        return ci.rssi to ci.linkSpeed
    }

    /** Host RUMBLE -> the vibrator of the pad in that slot (built-in pad: the device vibrator). Latest wins. */
    private fun rumble(pad: Int, low: Int, high: Int, durationMs: Int) {
        val amp = (maxOf(low, high) / 257).coerceIn(0, 255)
        val dev = pads.deviceForSlot(pad)
        val vm = dev?.vibratorManager
        val vib = if (vm != null && vm.vibratorIds.isNotEmpty()) vm.defaultVibrator
            else getSystemService(android.os.VibratorManager::class.java)?.defaultVibrator
        vib ?: return
        if (amp == 0 || durationMs == 0) { vib.cancel(); return }
        vib.vibrate(android.os.VibrationEffect.createOneShot(durationMs.toLong().coerceAtLeast(1), amp.coerceAtLeast(1)))
    }

    // ---------------- OLED / idle handling ----------------

    private fun setKeepOn(on: Boolean) {
        if (on == keepOn) return
        keepOn = on
        if (on) window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        else window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    }

    private fun setDimmed(d: Boolean) {
        if (d == dimmed) return
        dimmed = d
        if (d) {
            dimView.visibility = View.VISIBLE
            dimView.animate().alpha(0.8f).setDuration(3000).start()
            window.attributes = window.attributes.apply { screenBrightness = 0.02f }
        } else {
            dimView.animate().cancel(); dimView.alpha = 0f; dimView.visibility = View.GONE
            window.attributes = window.attributes.apply { screenBrightness = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE }
        }
    }

    private fun localInput() {
        lastLocalInput = SystemClock.uptimeMillis()
        if (dimmed) setDimmed(false)
    }

    private var statsShiftX = 0
    private var statsShiftY = 0
    private var lastShift = 0L
    private val stateBuf = LongArray(3)
    /** current stream is HDR10 PQ (from the host's STREAM_CONFIG) */
    private var hdrActive = false

    /**
     * HDR blocker 1 (android-video contract, BOARD 2026-12-11 21:01): while an HDR stream is shown the window runs at
     * t.windowBrightness (the panel boost; the host maps SDR white to t.sdrWhitePqNits), and our own SDR overlays are
     * scaled by t.overlayScaleSrgb so they keep the brightness they have at the user's slider. Restored on SDR / pause.
     */
    private var hdrTarget: DisplayVolume.HdrTarget? = null
    private var boostOn = false

    private fun updateHdrBoost() {
        val want = hdrActive && !paused
        val t = if (want) DisplayVolume.hdrTarget(DisplayVolume.slider(this)) else null
        val lp = window.attributes
        val wb = t?.windowBrightness ?: WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE
        if (lp.screenBrightness != wb) { lp.screenBrightness = wb; window.attributes = lp }
        val scale = t?.overlayScaleSrgb ?: 1f
        val fx = if (scale < 0.999f) android.graphics.RenderEffect.createColorFilterEffect(
            android.graphics.ColorMatrixColorFilter(android.graphics.ColorMatrix().apply { setScale(scale, scale, scale, 1f) }))
        else null
        statsView.setRenderEffect(fx); menuView.setRenderEffect(fx)
        if (t != null && t != hdrTarget && session != 0L)
            NativeBridge.sessionSetDisplayLuminance(session, t.sdrWhitePqNits.roundToInt(), t.peakPqNits.roundToInt(),
                DisplayVolume.slider(this))
        if (t != hdrTarget || want != boostOn) {
            Log.i(TAG, if (t == null) "hdr boost off (window brightness = system)" else
                "hdr boost: slider %.3f -> window %.2f, sdr white %.0f PQ nits, peak %.0f, overlay x%.3f sRGB (model %d)"
                    .format(DisplayVolume.slider(this), t.windowBrightness, t.sdrWhitePqNits, t.peakPqNits, t.overlayScaleSrgb, t.model))
        }
        hdrTarget = t; boostOn = want
    }
    private var paused = false

    private val tick = object : Runnable {
        override fun run() {
            val s = session
            if (s != 0L) {
                NativeBridge.sessionState(s, stateBuf)
                state = stateBuf[0]; msSinceFrameChange = stateBuf[1]
                val hdrNow = stateBuf[2] != 0L
                if (hdrNow != hdrActive) { hdrActive = hdrNow; updateHdrBoost() }
                // harness finished: write the CSVs while the stream is still up (adb pull afterwards)
                if (!csvDumped && SystemClock.uptimeMillis() > harnessEndAt) {
                    csvDumped = true; NativeBridge.harnessStop(s); dumpCsv(s)
                }
            }
            val now = SystemClock.uptimeMillis()
            val idleInput = now - lastLocalInput
            val dimAfter = settings.idleDimMinutes * 60_000L
            val streaming = state == 1L
            // dim when the user is away OR the host picture has not changed for the same time
            val idle = idleInput > dimAfter || (streaming && msSinceFrameChange > dimAfter)
            setDimmed(idle && harnessPeriod == 0)
            // keep the screen on only while streaming and not long-idle; after dim + 10 min the system may sleep
            setKeepOn(streaming && idleInput < dimAfter + 10 * 60_000L)

            if (s != 0L) wifiInfo()?.let { (rssi, mbps) -> NativeBridge.sessionSetLink(s, rssi, mbps) }
            if (statsView.visibility == View.VISIBLE && s != 0L) {
                statsView.text = NativeBridge.sessionStatsLine(s)
                if (now - lastShift > 60_000) {   // pixel-shift the overlay (OLED rule)
                    lastShift = now
                    statsShiftX = Random.nextInt(-12, 13); statsShiftY = Random.nextInt(-8, 9)
                    statsView.translationX = statsShiftX.toFloat(); statsView.translationY = statsShiftY.toFloat()
                }
            }
            if (state == 3L && s != 0L) { finish(); return }
            ui.postDelayed(this, 1000)
        }
    }

    // ---------------- input ----------------

    private var selectHeld = false
    private var startHeld = false
    private var r1Held = false

    private fun sendPad(p: PadState, evTimeMs: Long) {
        val s = session
        if (s == 0L || menuOpen) return
        NativeBridge.sendGamepad(s, p.index, 1, p.allButtons(), p.lx, p.ly, p.rx, p.ry, p.lt, p.rt, evTimeMs * 1_000_000L)
    }

    /** Select+Start = menu, Select+R1 = stats toggle (both chords are swallowed, not sent). */
    private fun chord(ev: KeyEvent): Boolean {
        val down = ev.action == KeyEvent.ACTION_DOWN
        when (ev.keyCode) {
            KeyEvent.KEYCODE_BUTTON_SELECT -> selectHeld = down
            KeyEvent.KEYCODE_BUTTON_START -> startHeld = down
            KeyEvent.KEYCODE_BUTTON_R1 -> r1Held = down
            else -> return false
        }
        if (down && selectHeld && startHeld) { releaseAllPads(ev.eventTime); openMenu(); return true }
        if (down && selectHeld && r1Held) { releaseAllPads(ev.eventTime); toggleStats(); return true }
        return false
    }

    private fun releaseAllPads(t: Long) {
        pads.all().forEach { p ->
            p.buttons = 0; p.hatBits = 0; p.keyDpadBits = 0; p.lt = 0; p.rt = 0
            p.lx = 0; p.ly = 0; p.rx = 0; p.ry = 0
            val s = session
            if (s != 0L) NativeBridge.sendGamepad(s, p.index, 1, 0, 0, 0, 0, 0, 0, 0, t * 1_000_000L)
        }
    }

    override fun dispatchKeyEvent(ev: KeyEvent): Boolean {
        localInput()
        if (menuOpen) {
            menuAutoHide()
            if (ev.keyCode == KeyEvent.KEYCODE_BUTTON_B && ev.action == KeyEvent.ACTION_UP) { closeMenu(); return true }
            return super.dispatchKeyEvent(ev)
        }
        if (pads.isGamepad(ev.device) && chord(ev)) return true
        if (pads.onKey(ev) { sendPad(it, ev.eventTime) }) return true
        // keyboard: Linux evdev code = scan code on hardware keyboards
        if (ev.keyCode == KeyEvent.KEYCODE_BACK && (ev.device == null || ev.device.isVirtual || !ev.device.isExternal)) {
            if (ev.action == KeyEvent.ACTION_UP) openMenu()
            return true
        }
        val code = linuxKey(ev)
        if (code in 1..255 && ev.repeatCount == 0) {
            val s = session
            if (s != 0L) NativeBridge.sendKeyboard(s, code, ev.action == KeyEvent.ACTION_DOWN, ev.eventTime * 1_000_000L)
            return true
        }
        return super.dispatchKeyEvent(ev)
    }

    private fun linuxKey(ev: KeyEvent): Int {
        if (ev.scanCode in 1..255) return ev.scanCode
        return KeyMap.toLinux(ev.keyCode)
    }

    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        localInput()
        if (!menuOpen && pads.onMotion(ev) { sendPad(it, ev.eventTime) }) return true
        return super.dispatchGenericMotionEvent(ev)
    }

    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        localInput()
        if (menuOpen) menuAutoHide()
        return super.dispatchTouchEvent(ev)
    }

    // ---------------- in-stream menu ----------------

    private val hideMenu = Runnable { closeMenu() }
    private fun menuAutoHide() { ui.removeCallbacks(hideMenu); ui.postDelayed(hideMenu, MENU_AUTOHIDE_MS) }

    private fun toggleStats() {
        statsView.visibility = if (statsView.visibility == View.VISIBLE) View.GONE else View.VISIBLE
    }

    private fun openMenu() {
        if (menuOpen) return
        menuOpen = true
        menuView.setContent {
            SwagTheme {
                StreamMenu(
                    statsOn = statsView.visibility == View.VISIBLE,
                    touchMode = touch.mode,
                    onResume = { closeMenu() },
                    onStats = { toggleStats(); closeMenu() },
                    hdrOn = hdrActive,
                    onHdr = {
                        // test 6: mid-session SDR<->HDR switch, no restart (host answers with a new STREAM_CONFIG + IDR)
                        val s = session
                        if (s != 0L) NativeBridge.sessionRequestHdr(s, !hdrActive)
                        closeMenu()
                    },
                    onTouchMode = { touch.mode = TouchMode.entries[(touch.mode.ordinal + 1) % TouchMode.entries.size]; closeMenu() },
                    onDisconnect = { finish() },
                )
            }
        }
        menuView.visibility = View.VISIBLE
        menuAutoHide()
    }

    private fun closeMenu() {
        ui.removeCallbacks(hideMenu)
        menuOpen = false
        menuView.visibility = View.GONE
        menuView.disposeComposition()
        surfaceView.requestFocus()
    }
}
