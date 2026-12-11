package com.swagstream.client.ui

import android.os.SystemClock
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import com.swagstream.client.AppModel
import com.swagstream.client.NativeBridge
import com.swagstream.client.Screen
import com.swagstream.client.data.Host
import kotlinx.coroutines.delay

private const val SEEN_WINDOW_MS = 6_000L

@Composable
fun HostsScreen(model: AppModel, onStart: (Host) -> Unit) {
    var now by remember { mutableLongStateOf(SystemClock.elapsedRealtime()) }
    LaunchedEffect(Unit) { while (true) { delay(1000); now = SystemClock.elapsedRealtime() } }

    Column(Modifier.fillMaxSize().padding(24.dp)) {
        Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
            Title("swagstream", Modifier.weight(1f))
            FocusCard(onClick = { model.screen = Screen.ADD_HOST }) { Label("Add host by IP") }
            Spacer(Modifier.width(12.dp))
            FocusCard(onClick = { model.screen = Screen.SETTINGS }) { Label("Settings") }
        }
        Spacer(Modifier.padding(8.dp))
        val hosts = model.hosts
        if (hosts.isEmpty()) {
            Label("Looking for hosts on this network (UDP ${Host.DISCOVERY_PORT})...", color = Swag.TextDim)
        }
        LazyColumn(verticalArrangement = Arrangement.spacedBy(10.dp)) {
            items(hosts, key = { it.key }) { h ->
                val seen = h.lastSeenMs > 0 && now - h.lastSeenMs < SEEN_WINDOW_MS
                val issue = model.issueFor(h)
                val (status, color) = when {
                    issue != null -> issue to Swag.Warn
                    !h.paired -> "Needs pairing" to Swag.Warn
                    seen || h.manual -> "Ready" to Swag.Good
                    else -> "Not seen" to Swag.TextDim
                }
                FocusCard(
                    onClick = {
                        if (h.paired && issue == null) onStart(h)
                        else { model.pairTarget = h; model.pairStatus = issue ?: ""; model.screen = Screen.PAIR }
                    },
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Column(Modifier.weight(1f)) {
                            Label(h.name, size = 18)
                            Label("${h.address}:${h.port}" + if (seen) "" else if (h.manual) "  (manual)" else "",
                                color = Swag.TextDim, size = 13)
                        }
                        Label(status, color = color)
                    }
                }
            }
        }
        Spacer(Modifier.weight(1f))
        Label(remember { NativeBridge.nativeBuildInfo() }, color = Swag.TextDim, size = 11)
    }
}

@Composable
fun AddHostScreen(model: AppModel) {
    var addr by remember { androidx.compose.runtime.mutableStateOf("192.168.50.") }
    var port by remember { androidx.compose.runtime.mutableStateOf(Host.DEFAULT_MEDIA_PORT.toString()) }
    Column(Modifier.fillMaxSize().padding(24.dp), verticalArrangement = Arrangement.spacedBy(14.dp)) {
        Title("Add host by IP")
        DarkField("Address", addr) { addr = it.trim() }
        DarkField("Port", port, numeric = true) { port = it.filter(Char::isDigit).take(5) }
        Row {
            FocusCard(onClick = {
                val p = port.toIntOrNull() ?: Host.DEFAULT_MEDIA_PORT
                if (addr.isNotBlank()) { model.addManual(addr, p); model.screen = Screen.HOSTS }
            }) { Label("Add") }
            Spacer(Modifier.width(12.dp))
            FocusCard(onClick = { model.screen = Screen.HOSTS }) { Label("Cancel", color = Swag.TextDim) }
        }
    }
}
