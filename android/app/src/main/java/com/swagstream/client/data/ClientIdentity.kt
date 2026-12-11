package com.swagstream.client.data

import android.content.Context
import android.os.Build
import java.security.SecureRandom

/** This client's stable random 16-byte id (PROTOCOL §4) + display name. */
object ClientIdentity {
    fun id(ctx: Context): ByteArray {
        val p = ctx.getSharedPreferences("identity", Context.MODE_PRIVATE)
        p.getString("client_id", null)?.let { return it.hexToBytes() }
        val b = ByteArray(16).also { SecureRandom().nextBytes(it) }
        p.edit().putString("client_id", b.toHex()).apply()
        return b
    }

    fun name(): String = "${Build.MANUFACTURER} ${Build.MODEL}".trim().take(64)
}

fun ByteArray.toHex(): String = joinToString("") { "%02x".format(it) }
fun String.hexToBytes(): ByteArray = ByteArray(length / 2) { substring(it * 2, it * 2 + 2).toInt(16).toByte() }
