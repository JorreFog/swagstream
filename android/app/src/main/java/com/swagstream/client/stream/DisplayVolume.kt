package com.swagstream.client.stream

import android.content.Context
import android.database.ContentObserver
import android.os.Handler
import android.provider.Settings
import android.util.Log
import android.view.Display

/**
 * The display volume the host should tone-map to, for the CURRENT brightness (HDR.md "OWNER EYE TEST", blocker 1).
 *
 * On the Odin the HDR output scales with the brightness slider like SDR does (android-video, 2026-12-11), so the
 * static Display.getHdrCapabilities() numbers are only right at full brightness. [effective] is the single place that
 * maps (static caps, brightness) -> what the user sees; android-video owns the model. Until it lands this returns the
 * static caps unchanged, so behaviour is as before; the observer + CLIENT_CAPS re-send path is live and tested.
 */
object DisplayVolume {
    private const val TAG = "swagdisplay"

    data class Volume(val maxNits: Int, val avgNits: Int, val minMilliNits: Int)

    /** Brightness as the system has it: 0..1 (screen_brightness_float when present, else the 0..255 int). */
    fun brightness(ctx: Context): Float {
        val cr = ctx.contentResolver
        val f = runCatching { Settings.System.getFloat(cr, "screen_brightness_float") }.getOrNull()
        if (f != null && f >= 0f) return f.coerceIn(0f, 1f)
        return (Settings.System.getInt(cr, Settings.System.SCREEN_BRIGHTNESS, 255) / 255f).coerceIn(0f, 1f)
    }

    fun static(display: Display?): Volume {
        val c = display?.hdrCapabilities
        return Volume((c?.desiredMaxLuminance ?: 0f).toInt(), (c?.desiredMaxAverageLuminance ?: 0f).toInt(),
            ((c?.desiredMinLuminance ?: 0f) * 1000f).toInt())
    }

    /** Test only (intent extra volume_test=true): scale peak/avg linearly with brightness to exercise the re-send path. */
    @Volatile var linearTest = false

    /** TODO(android-video): brightness -> effective volume. Identity until the model is defined. */
    fun effective(display: Display?, brightness: Float): Volume {
        val v = static(display)
        return if (!linearTest) v else Volume((v.maxNits * brightness).toInt(), (v.avgNits * brightness).toInt(), v.minMilliNits)
    }

    /** The system brightness slider position 0..1 as android-video's model expects it: (SCREEN_BRIGHTNESS - 1) / 254. */
    fun slider(ctx: Context): Float =
        ((Settings.System.getInt(ctx.contentResolver, Settings.System.SCREEN_BRIGHTNESS, 255) - 1) / 254f).coerceIn(0f, 1f)

    /** android-video's HDR display target for a slider position (swv_hdr_display_target_for, HDR blocker 1). */
    data class HdrTarget(val windowBrightness: Float, val sdrWhitePqNits: Float, val peakPqNits: Float,
                         val overlayScaleSrgb: Float, val overlayScaleLinear: Float, val model: Int)

    fun hdrTarget(slider: Float): HdrTarget? = com.swagstream.client.NativeBridge.hdrDisplayTarget(slider)?.let {
        HdrTarget(it[0], it[1], it[2], it[3], it[4], it[5].toInt())
    }

    /** Calls [onChange] (debounced 250 ms, main thread) whenever the system brightness changes. */
    class Watcher(private val ctx: Context, private val handler: Handler, private val onChange: (Float) -> Unit) {
        private val fire = Runnable { val b = brightness(ctx); Log.i(TAG, "brightness now %.3f".format(b)); onChange(b) }
        private val obs = object : ContentObserver(handler) {
            override fun onChange(selfChange: Boolean) { handler.removeCallbacks(fire); handler.postDelayed(fire, 250) }
        }
        fun start() {
            val cr = ctx.contentResolver
            cr.registerContentObserver(Settings.System.getUriFor(Settings.System.SCREEN_BRIGHTNESS), false, obs)
            cr.registerContentObserver(Settings.System.getUriFor("screen_brightness_float"), false, obs)
        }
        fun stop() { ctx.contentResolver.unregisterContentObserver(obs); handler.removeCallbacks(fire) }
    }
}
