package com.swagstream.client.ui

import android.os.SystemClock
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import kotlinx.coroutines.delay

/** Shared "last user input" clock; activities bump it from dispatch*Event. */
object InputClock {
    var lastInputMs by mutableLongStateOf(SystemClock.uptimeMillis())
        private set
    fun bump() { lastInputMs = SystemClock.uptimeMillis() }
}

/**
 * Black scrim that fades in after [afterMs] without input (menus: 90 s, OLED rule) and drops instantly on input.
 * The system screen timeout still applies on top (menus never hold keep-screen-on).
 */
@Composable
fun IdleDim(afterMs: Long = 90_000, dimAlpha: Float = 0.85f) {
    var idle by remember { mutableStateOf(false) }
    val last = InputClock.lastInputMs
    LaunchedEffect(last) {
        idle = false
        delay(afterMs)
        idle = true
    }
    val a by animateFloatAsState(if (idle) dimAlpha else 0f, tween(if (idle) 4000 else 120), label = "dim")
    if (a > 0f) Box(Modifier.fillMaxSize().background(Color.Black.copy(alpha = a)))
}
