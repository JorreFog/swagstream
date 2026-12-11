package com.swagstream.client.net

import android.content.Context
import android.net.ConnectivityManager
import android.os.SystemClock
import android.util.Log
import com.swagstream.client.data.ClientIdentity
import com.swagstream.client.data.Host
import com.swagstream.client.data.toHex
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.isActive
import kotlinx.coroutines.withContext
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** PROTOCOL.md §5: DISCOVER broadcast to UDP 9901 every 1 s, ANNOUNCE unicast replies. */
object Discovery {
    private const val TAG = "swagdisc"
    private val MAGIC = byteArrayOf('S'.code.toByte(), 'W'.code.toByte(), 'A'.code.toByte(), 'G'.code.toByte())
    const val WIRE_VERSION = 1

    fun buildDiscover(clientId: ByteArray): ByteArray =
        ByteBuffer.allocate(24).order(ByteOrder.LITTLE_ENDIAN).apply {
            put(MAGIC); put(WIRE_VERSION.toByte()); put(1); putShort(0); put(clientId, 0, 16)
        }.array()

    /** Parses an ANNOUNCE; returns null for anything else. */
    fun parseAnnounce(buf: ByteArray, len: Int, from: InetAddress): Host? {
        if (len < 28) return null
        for (i in 0 until 4) if (buf[i] != MAGIC[i]) return null
        val bb = ByteBuffer.wrap(buf, 0, len).order(ByteOrder.LITTLE_ENDIAN)
        bb.position(5)
        if (bb.get().toInt() != 2) return null
        val port = bb.short.toInt() and 0xffff
        val hostId = ByteArray(16).also { bb.get(it) }
        val minV = bb.get().toInt() and 0xff
        val maxV = bb.get().toInt() and 0xff
        val paired = bb.get().toInt() != 0
        val nameLen = bb.get().toInt() and 0xff
        if (WIRE_VERSION !in minV..maxV) Log.w(TAG, "host ${from.hostAddress} speaks v$minV..$maxV, we speak $WIRE_VERSION")
        val name = if (bb.remaining() >= nameLen) String(buf, bb.position(), nameLen, Charsets.UTF_8) else from.hostAddress ?: "?"
        return Host(name = name, address = from.hostAddress ?: return null, port = port, hostId = hostId.toHex(),
            paired = false, lastSeenMs = SystemClock.elapsedRealtime()).also { it.hostSaysPaired = paired }
    }

    private fun broadcastTargets(ctx: Context): List<InetAddress> {
        val out = mutableListOf<InetAddress>(InetAddress.getByName("255.255.255.255"))
        runCatching {
            val cm = ctx.getSystemService(ConnectivityManager::class.java)
            val lp = cm.getLinkProperties(cm.activeNetwork)
            lp?.linkAddresses?.forEach { la ->
                val a = la.address
                if (a is Inet4Address && !a.isLoopbackAddress) {
                    val ip = ByteBuffer.wrap(a.address).int
                    val mask = if (la.prefixLength == 0) 0 else -1 shl (32 - la.prefixLength)
                    out += InetAddress.getByAddress(ByteBuffer.allocate(4).putInt(ip or mask.inv()).array())
                }
            }
        }
        return out.distinct()
    }

    /** Runs until the coroutine is cancelled; [onHost] is called on the IO dispatcher for every ANNOUNCE. */
    suspend fun run(ctx: Context, onHost: suspend (Host) -> Unit) = withContext(Dispatchers.IO) {
        val pkt = buildDiscover(ClientIdentity.id(ctx))
        val sock = DatagramSocket().apply { broadcast = true; soTimeout = 200 }
        try {
            val targets = broadcastTargets(ctx)
            val buf = ByteArray(512)
            var nextSend = 0L
            while (currentCoroutineContext().isActive) {
                val now = SystemClock.elapsedRealtime()
                if (now >= nextSend) {
                    targets.forEach { t ->
                        runCatching { sock.send(DatagramPacket(pkt, pkt.size, t, Host.DISCOVERY_PORT)) }
                            .onFailure { Log.d(TAG, "send to $t: $it") }
                    }
                    nextSend = now + 1000
                }
                val dp = DatagramPacket(buf, buf.size)
                try {
                    sock.receive(dp)
                    parseAnnounce(buf, dp.length, dp.address)?.let { withContext(Dispatchers.Main) { onHost(it) } }
                } catch (_: SocketTimeoutException) {
                }
            }
        } finally {
            sock.close()
        }
    }
}
