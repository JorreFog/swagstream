package com.swagstream.client

import android.app.Application
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import com.swagstream.client.data.Host
import com.swagstream.client.data.HostIssues
import com.swagstream.client.data.HostStore
import com.swagstream.client.data.StreamSettings
import com.swagstream.client.net.Discovery
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch

enum class Screen { HOSTS, ADD_HOST, PAIR, SETTINGS }

/** UI state for the menu activity. Discovery runs only while the host list is visible. */
class AppModel(app: Application) : AndroidViewModel(app) {
    private val store = HostStore(app)

    var screen by mutableStateOf(Screen.HOSTS)
    var settings by mutableStateOf(StreamSettings.load(app))
        private set
    val saved = mutableStateListOf<Host>().apply { addAll(store.load()) }
    val discovered = mutableStateListOf<Host>()
    var pairTarget by mutableStateOf<Host?>(null)
    var pairStatus by mutableStateOf("")

    private var discoveryJob: Job? = null

    /** saved + discovered, merged by host key / address; discovered entries update address and liveness. */
    val hosts: List<Host>
        get() {
            val out = LinkedHashMap<String, Host>()
            saved.forEach { out[it.key] = it }
            discovered.forEach { d ->
                val match = out.values.firstOrNull { it.key == d.key || (it.address == d.address && it.port == d.port) }
                // a different host id at the same address (host reinstalled / new identity): our pair key is stale
                val stale = match != null && match.paired && match.hostId.isNotEmpty() && d.hostId.isNotEmpty() &&
                    !match.hostId.equals(d.hostId, true)
                if (stale && issueFor(match!!) == null) setIssue(match, HostIssues.NEW_IDENTITY)
                if (match != null) out[match.key] = match.copy(address = d.address, port = d.port, lastSeenMs = d.lastSeenMs,
                    name = if (match.name == match.address) d.name else match.name,
                    hostId = d.hostId.ifEmpty { match.hostId },
                    paired = match.paired && !stale).also { it.hostSaysPaired = d.hostSaysPaired }
                else out[d.key] = d
            }
            return out.values.toList()
        }

    fun updateSettings(s: StreamSettings) { settings = s; s.save(getApplication()) }

    fun addManual(address: String, port: Int) {
        val h = Host(name = address, address = address, port = port, manual = true)
        store.upsert(h); reloadSaved()
    }

    fun forget(h: Host) { store.remove(h); reloadSaved() }

    fun markPaired(h: Host, pairKey: String, hostId: String) {
        HostIssues.clear(getApplication(), h.address, h.port)
        store.upsert(h.copy(paired = true, pairKey = pairKey, hostId = hostId.ifEmpty { h.hostId }, manual = true))
        reloadSaved()
    }

    private fun reloadSaved() { saved.clear(); saved.addAll(store.load()); reloadIssues() }

    /** host problems to show in the list (see [HostIssues]); re-read whenever the list becomes visible */
    val issues = androidx.compose.runtime.mutableStateMapOf<String, String>()
    fun reloadIssues() {
        issues.clear()
        saved.forEach { h -> HostIssues.get(getApplication(), h.address, h.port)?.let { issues["${h.address}:${h.port}"] = it } }
    }
    fun issueFor(h: Host): String? = issues["${h.address}:${h.port}"]
    private fun setIssue(h: Host, issue: String) {
        HostIssues.set(getApplication(), h.address, h.port, issue)
        viewModelScope.launch { issues["${h.address}:${h.port}"] = issue }   // not during the getter's read
    }

    fun startDiscovery() {
        reloadIssues()
        if (discoveryJob?.isActive == true) return
        discoveryJob = viewModelScope.launch {
            Discovery.run(getApplication()) { found ->
                val i = discovered.indexOfFirst { it.key == found.key }
                if (i >= 0) discovered[i] = found else discovered.add(found)
            }
        }
    }

    fun stopDiscovery() { discoveryJob?.cancel(); discoveryJob = null }
}
