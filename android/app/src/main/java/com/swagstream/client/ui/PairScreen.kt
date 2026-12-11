package com.swagstream.client.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.swagstream.client.AppModel
import com.swagstream.client.NativeBridge
import com.swagstream.client.Screen
import com.swagstream.client.data.ClientIdentity
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * PROTOCOL §4: PAIR_START is sent when this screen opens (the host then shows a 6-digit PIN), the user enters the
 * PIN here with a controller-navigable keypad, PAIR_RESPONSE/CONFIRM run in native code (CPace in common/).
 */
@Composable
fun PairScreen(model: AppModel) {
    val host = model.pairTarget ?: run { model.screen = Screen.HOSTS; return }
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    var pin by remember { mutableStateOf("") }
    var handle by remember { mutableLongStateOf(0L) }
    var busy by remember { mutableStateOf(true) }

    LaunchedEffect(host.key) {
        model.pairStatus = "Contacting ${host.name}..."
        val h = withContext(Dispatchers.IO) {
            NativeBridge.pairStart(host.address, host.port, ClientIdentity.id(ctx), ClientIdentity.name())
        }
        handle = h
        busy = false
        model.pairStatus = if (h != 0L) "Enter the PIN shown on the host" else "Host did not answer: ${NativeBridge.lastError()}"
    }
    DisposableEffect(Unit) { onDispose { if (handle != 0L) NativeBridge.pairCancel(handle) } }

    fun submit() {
        if (pin.length != 6 || handle == 0L || busy) return
        busy = true
        model.pairStatus = "Pairing..."
        val hnd = handle
        scope.launch {
            val r = withContext(Dispatchers.IO) { NativeBridge.pairFinish(hnd, pin) }
            handle = 0L
            busy = false
            if (r.startsWith("ok:")) {
                val (_, hostId, key) = r.split(":")
                model.markPaired(host, key, hostId)
                model.pairStatus = "Paired"
                model.screen = Screen.HOSTS
            } else {
                pin = ""
                model.pairStatus = "Failed: ${r.removePrefix("err:")}. Go back and try again (a new PIN is needed)."
            }
        }
    }

    // landscape: keypad on the left, title/status/PIN on the right (everything fits on 1080 px without scrolling)
    Row(Modifier.fillMaxSize().padding(24.dp)) {
        Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
            val rows = listOf("123", "456", "789", "<0>")
            rows.forEach { r ->
                Row {
                    r.forEach { c ->
                        FocusCard(onClick = {
                            when (c) {
                                '<' -> pin = pin.dropLast(1)
                                '>' -> submit()
                                else -> if (pin.length < 6) pin += c
                            }
                        }) {
                            Label(when (c) { '<' -> "Del"; '>' -> "OK"; else -> " $c " }, size = 20)
                        }
                        Spacer(Modifier.width(10.dp))
                    }
                }
            }
        }
        Spacer(Modifier.width(40.dp))
        Column(verticalArrangement = Arrangement.spacedBy(12.dp)) {
            Title("Pair with ${host.name}")
            Label(model.pairStatus, color = Swag.TextDim)
            Label(pin.padEnd(6, '·').chunked(1).joinToString(" "), size = 32, color = Swag.Accent)
            FocusCard(onClick = { model.screen = Screen.HOSTS }) { Label("Cancel", color = Swag.TextDim) }
        }
    }
}
