package com.swagstream.client.data

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject

/** A host the client knows about. [hostId] is the host's stable id from discovery/pairing (hex), may be empty for manual entries. */
data class Host(
    val name: String,
    val address: String,
    val port: Int = DEFAULT_MEDIA_PORT,
    val hostId: String = "",
    val paired: Boolean = false,
    val manual: Boolean = false,
    /** pairing secret material, hex; stored app-private */
    val pairKey: String = "",
    val lastSeenMs: Long = 0,
) {
    /** from discovery: the host already knows this client_id (not persisted) */
    var hostSaysPaired: Boolean = false

    val key get() = if (hostId.isNotEmpty()) hostId else "$address:$port"

    fun toJson(): JSONObject = JSONObject()
        .put("name", name).put("address", address).put("port", port).put("hostId", hostId)
        .put("paired", paired).put("manual", manual).put("pairKey", pairKey)

    companion object {
        const val DEFAULT_MEDIA_PORT = 9900
        const val DISCOVERY_PORT = 9901
        fun fromJson(o: JSONObject) = Host(
            name = o.optString("name"), address = o.optString("address"),
            port = o.optInt("port", DEFAULT_MEDIA_PORT), hostId = o.optString("hostId"),
            paired = o.optBoolean("paired"), manual = o.optBoolean("manual"), pairKey = o.optString("pairKey"),
        )
    }
}

/** Saved hosts (manual + paired) in app-private SharedPreferences. */
class HostStore(ctx: Context) {
    private val prefs = ctx.getSharedPreferences("hosts", Context.MODE_PRIVATE)

    fun load(): List<Host> {
        val arr = runCatching { JSONArray(prefs.getString("list", "[]")) }.getOrElse { JSONArray() }
        return (0 until arr.length()).map { Host.fromJson(arr.getJSONObject(it)) }
    }

    fun save(hosts: List<Host>) {
        val arr = JSONArray()
        hosts.filter { it.manual || it.paired }.forEach { arr.put(it.toJson()) }
        prefs.edit().putString("list", arr.toString()).apply()
    }

    fun upsert(h: Host) = save(load().filterNot { it.key == h.key || (it.address == h.address && it.port == h.port) } + h)
    fun remove(h: Host) = save(load().filterNot { it.key == h.key })
}

/**
 * Why a saved host can't be used right now, shown instead of a bare "Needs pairing" (keyed by address:port).
 * Written by the stream activity (hello rejected) and the host list (host identity changed); cleared by a
 * successful pairing or stream start.
 */
object HostIssues {
    const val REJECTED = "Host rejected this device (re-pair?)"
    const val NEW_IDENTITY = "Host identity changed (re-pair?)"
    private fun prefs(ctx: Context) = ctx.getSharedPreferences("host_issues", Context.MODE_PRIVATE)
    fun get(ctx: Context, address: String, port: Int): String? = prefs(ctx).getString("$address:$port", null)
    fun set(ctx: Context, address: String, port: Int, issue: String) = prefs(ctx).edit().putString("$address:$port", issue).apply()
    fun clear(ctx: Context, address: String, port: Int) = prefs(ctx).edit().remove("$address:$port").apply()
}
