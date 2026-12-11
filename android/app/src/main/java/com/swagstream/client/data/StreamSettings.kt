package com.swagstream.client.data

import android.content.Context
import android.content.SharedPreferences

enum class Codec(val label: String) { HEVC("HEVC"), AV1("AV1") }
/** AUTO = HDR10 when the display reports HDR10 support (Display.getHdrCapabilities). */
enum class HdrMode(val label: String) { AUTO("Auto"), ON("On"), OFF("Off") }
enum class TouchMode(val label: String) { TOUCH("Touch"), TRACKPAD("Trackpad"), MOUSE("Direct mouse") }

data class Resolution(val width: Int, val height: Int) {
    val label get() = "${width}x$height"
    companion object {
        val choices = listOf(Resolution(1280, 720), Resolution(1920, 1080), Resolution(2560, 1440))
    }
}

/** User stream settings, persisted in SharedPreferences. bitrateKbps == 0 means "auto" (host congestion control). */
data class StreamSettings(
    val resolution: Resolution = Resolution(1920, 1080),
    val fps: Int = 120,
    val codec: Codec = Codec.HEVC,
    val bitrateKbps: Int = 0,
    val hdrMode: HdrMode = HdrMode.AUTO,
    val tenBit: Boolean = true,
    val stats: Boolean = false,
    val touchMode: TouchMode = TouchMode.TRACKPAD,
    val audio: Boolean = true,
    /** minutes without local input before the stream view dims (OLED rule) */
    val idleDimMinutes: Int = 3,
) {
    val bitrateAuto get() = bitrateKbps == 0

    fun save(ctx: Context) {
        prefs(ctx).edit()
            .putInt("w", resolution.width).putInt("h", resolution.height)
            .putInt("fps", fps).putString("codec", codec.name)
            .putInt("kbps", bitrateKbps).putString("hdrMode", hdrMode.name).putBoolean("tenbit", tenBit)
            .putBoolean("stats", stats).putString("touch", touchMode.name)
            .putBoolean("audio", audio).putInt("idleDim", idleDimMinutes)
            .apply()
    }

    companion object {
        private fun prefs(ctx: Context): SharedPreferences =
            ctx.getSharedPreferences("stream_settings", Context.MODE_PRIVATE)

        fun load(ctx: Context): StreamSettings {
            val p = prefs(ctx)
            val d = StreamSettings()
            return StreamSettings(
                resolution = Resolution(p.getInt("w", d.resolution.width), p.getInt("h", d.resolution.height)),
                fps = p.getInt("fps", d.fps),
                codec = runCatching { Codec.valueOf(p.getString("codec", d.codec.name)!!) }.getOrDefault(d.codec),
                bitrateKbps = p.getInt("kbps", d.bitrateKbps),
                hdrMode = runCatching { HdrMode.valueOf(p.getString("hdrMode", d.hdrMode.name)!!) }.getOrDefault(d.hdrMode),
                tenBit = p.getBoolean("tenbit", d.tenBit),
                stats = p.getBoolean("stats", d.stats),
                touchMode = runCatching { TouchMode.valueOf(p.getString("touch", d.touchMode.name)!!) }
                    .getOrDefault(d.touchMode),
                audio = p.getBoolean("audio", d.audio),
                idleDimMinutes = p.getInt("idleDim", d.idleDimMinutes),
            )
        }
    }
}
