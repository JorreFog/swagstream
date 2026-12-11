package com.swagstream.client.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.key.Key
import androidx.compose.ui.input.key.KeyEventType
import androidx.compose.ui.input.key.key
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.input.key.type
import androidx.compose.ui.unit.dp
import com.swagstream.client.AppModel
import com.swagstream.client.Screen
import com.swagstream.client.data.Codec
import com.swagstream.client.data.HdrMode
import com.swagstream.client.data.Resolution
import com.swagstream.client.data.StreamSettings
import com.swagstream.client.data.TouchMode

private val BITRATES = listOf(0, 20_000, 40_000, 60_000, 80_000, 100_000, 150_000, 200_000)
private val DIM_MINUTES = listOf(1, 2, 3, 5, 10)

private fun <T> List<T>.step(cur: T, d: Int): T {
    val i = indexOf(cur).let { if (it < 0) 0 else it }
    return this[(i + d + size) % size]
}

/** Controller-friendly row: A / click / dpad-right = next value, dpad-left = previous. */
@Composable
private fun ChoiceRow(label: String, value: String, hint: String = "", onStep: (Int) -> Unit) {
    FocusCard(
        onClick = { onStep(1) },
        modifier = Modifier.fillMaxWidth().onPreviewKeyEvent {
            if (it.type != KeyEventType.KeyDown) return@onPreviewKeyEvent false
            when (it.key) {
                Key.DirectionLeft -> { onStep(-1); true }
                Key.DirectionRight -> { onStep(1); true }
                else -> false
            }
        },
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Column(Modifier.weight(1f)) {
                Label(label)
                if (hint.isNotEmpty()) Label(hint, color = Swag.TextDim, size = 12)
            }
            Label("‹  $value  ›", color = Swag.Accent)
        }
    }
}

@Composable
fun SettingsScreen(model: AppModel) {
    val s = model.settings
    fun set(n: StreamSettings) = model.updateSettings(n)
    Column(
        Modifier.fillMaxSize().padding(24.dp).verticalScroll(rememberScrollState()),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Title("Stream settings")
        ChoiceRow("Resolution", s.resolution.label) { set(s.copy(resolution = Resolution.choices.step(s.resolution, it))) }
        ChoiceRow("Frame rate", "${s.fps} fps", "120 matches the Odin panel") {
            set(s.copy(fps = listOf(60, 120).step(s.fps, it)))
        }
        ChoiceRow("Codec", s.codec.label) { set(s.copy(codec = Codec.entries.step(s.codec, it))) }
        ChoiceRow(
            "Bitrate", if (s.bitrateAuto) "Auto" else "${s.bitrateKbps / 1000} Mbit/s",
            "Auto = host congestion control. Above 70 Mbit/s the low-latency decoder is outside its rated range.",
        ) { set(s.copy(bitrateKbps = BITRATES.step(s.bitrateKbps, it))) }
        ChoiceRow("10-bit", onOff(s.tenBit), "Less banding at the same bitrate") { set(s.copy(tenBit = !s.tenBit)) }
        ChoiceRow("HDR", s.hdrMode.label, "HDR10, tone-mapped on the host to this panel. Auto = on when the display supports HDR10") {
            set(s.copy(hdrMode = HdrMode.entries.step(s.hdrMode, it)))
        }
        ChoiceRow("Audio", onOff(s.audio)) { set(s.copy(audio = !s.audio)) }
        ChoiceRow("Touch screen", s.touchMode.label, "Touch, trackpad (relative mouse) or direct mouse") {
            set(s.copy(touchMode = TouchMode.entries.step(s.touchMode, it)))
        }
        ChoiceRow("Stats overlay", onOff(s.stats), "Dim one-line overlay that moves; toggle in-stream with Select+R1") {
            set(s.copy(stats = !s.stats))
        }
        ChoiceRow("Dim idle stream after", "${s.idleDimMinutes} min", "No local input for this long dims the picture") {
            set(s.copy(idleDimMinutes = DIM_MINUTES.step(s.idleDimMinutes, it)))
        }
        FocusCard(onClick = { model.screen = Screen.HOSTS }) { Label("Done") }
    }
}

private fun onOff(b: Boolean) = if (b) "On" else "Off"
