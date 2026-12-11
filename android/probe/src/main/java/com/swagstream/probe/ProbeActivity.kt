package com.swagstream.probe

import android.app.Activity
import android.content.Intent
import android.media.projection.MediaProjectionManager
import android.os.Bundle
import android.util.Log

/**
 * Starts / stops the probe. Usage (adb):
 *   adb shell appops set com.swagstream.probe PROJECT_MEDIA allow      (once: no consent dialog)
 *   adb shell am start -n com.swagstream.probe/.ProbeActivity --ei secs 150 --es region 0.25,0.25,0.75,0.75 \
 *       [--ei w 480 --ei h 270] [--es out probe.csv]
 *   adb shell am start -n com.swagstream.probe/.ProbeActivity --ez stop true      (stop early; CSV is written)
 * CSV: /sdcard/Android/data/com.swagstream.probe/files/<out>
 * Start the probe BEFORE the app under test: this activity comes to the front for a moment.
 */
class ProbeActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (intent.getBooleanExtra("stop", false)) {
            startService(Intent(this, ProbeService::class.java).setAction(ProbeService.ACTION_STOP))
            finish(); return
        }
        val mpm = getSystemService(MediaProjectionManager::class.java)
        startActivityForResult(mpm.createScreenCaptureIntent(), 1)
    }

    @Deprecated("framework API")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (resultCode != RESULT_OK || data == null) {
            Log.e(ProbeService.TAG, "screen capture not granted (appops set com.swagstream.probe PROJECT_MEDIA allow?)")
            finish(); return
        }
        val i = Intent(this, ProbeService::class.java)
            .putExtra("code", resultCode).putExtra("data", data)
            .putExtra("secs", intent.getIntExtra("secs", 150))
            .putExtra("w", intent.getIntExtra("w", 480)).putExtra("h", intent.getIntExtra("h", 270))
            .putExtra("region", intent.getStringExtra("region") ?: "0.25,0.25,0.75,0.75")
            .putExtra("out", intent.getStringExtra("out") ?: "probe.csv")
        startForegroundService(i)
        finish()
    }
}
