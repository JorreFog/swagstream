package com.swagstream.client.stream

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.unit.dp
import com.swagstream.client.data.TouchMode
import com.swagstream.client.ui.FocusCard
import com.swagstream.client.ui.Label
import com.swagstream.client.ui.Swag

/** In-stream menu: small, dark, left edge (moves nothing bright over the picture); auto-hides after 8 s. */
@Composable
fun StreamMenu(
    statsOn: Boolean, touchMode: TouchMode, hdrOn: Boolean,
    onResume: () -> Unit, onStats: () -> Unit, onHdr: () -> Unit, onTouchMode: () -> Unit, onDisconnect: () -> Unit,
) {
    val first = remember { FocusRequester() }
    LaunchedEffect(Unit) { runCatching { first.requestFocus() } }
    Box(Modifier.fillMaxSize().background(Color.Black.copy(alpha = 0.55f)), contentAlignment = Alignment.CenterStart) {
        Column(Modifier.padding(32.dp).width(300.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            FocusCard(onResume, Modifier.focusRequester(first)) { Label("Resume") }
            FocusCard(onStats) { Label(if (statsOn) "Hide stats" else "Show stats") }
            FocusCard(onHdr) { Label(if (hdrOn) "HDR: on (switch to SDR)" else "HDR: off (switch to HDR10)") }
            FocusCard(onTouchMode) { Label("Touch: ${touchMode.label}") }
            FocusCard(onDisconnect) { Label("Disconnect", color = Swag.Bad) }
            Label("Select+Start: menu   Select+R1: stats", color = Swag.TextDim, size = 11)
        }
    }
}
