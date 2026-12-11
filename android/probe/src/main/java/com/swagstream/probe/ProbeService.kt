package com.swagstream.probe

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Intent
import android.content.pm.ServiceInfo
import android.graphics.PixelFormat
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.ImageReader
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.Process
import android.util.Log
import java.io.File

/**
 * Mirrors the screen into a small VirtualDisplay and logs, for every composed frame:
 *   ts_ns    Image.getTimestamp() (SurfaceFlinger's timestamp for that composition, CLOCK_MONOTONIC)
 *   rx_ns    System.nanoTime() when the probe got the image (CLOCK_MONOTONIC)
 *   luma     mean (R+2G+B)/4 of the region, 0..255
 * The virtual display is only composed when something on screen changes; the marker app keeps a moving bar for that.
 */
class ProbeService : Service() {
    companion object {
        const val TAG = "swagprobe"
        const val ACTION_STOP = "stop"
    }

    private var thread: HandlerThread? = null
    private var handler: Handler? = null
    private var projection: MediaProjection? = null
    private var display: VirtualDisplay? = null
    private var reader: ImageReader? = null
    private val rows = StringBuilder(1 shl 20)
    private var frames = 0
    private var out = "probe.csv"
    private var stopped = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent == null) return START_NOT_STICKY
        if (intent.action == ACTION_STOP) { finish("stop requested"); return START_NOT_STICKY }
        if (projection != null) return START_NOT_STICKY

        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel("probe", "probe", NotificationManager.IMPORTANCE_LOW))
        val n = Notification.Builder(this, "probe").setContentTitle("swag-probe running")
            .setSmallIcon(android.R.drawable.presence_video_online).build()
        startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION)

        val w = intent.getIntExtra("w", 480)
        val h = intent.getIntExtra("h", 270)
        val secs = intent.getIntExtra("secs", 150)
        out = intent.getStringExtra("out") ?: "probe.csv"
        val r = (intent.getStringExtra("region") ?: "0.25,0.25,0.75,0.75").split(",").map { it.trim().toFloat() }
        val x0 = (r[0] * w).toInt().coerceIn(0, w - 1); val y0 = (r[1] * h).toInt().coerceIn(0, h - 1)
        val x1 = (r[2] * w).toInt().coerceIn(x0 + 1, w); val y1 = (r[3] * h).toInt().coerceIn(y0 + 1, h)
        rows.append("# w=$w h=$h region=${r.joinToString(",")} px=$x0,$y0-$x1,$y1\nts_ns,rx_ns,luma\n")

        val mpm = getSystemService(MediaProjectionManager::class.java)
        @Suppress("DEPRECATION")
        val data: Intent = intent.getParcelableExtra("data")!!
        val mp = mpm.getMediaProjection(intent.getIntExtra("code", 0), data)
            ?: run { Log.e(TAG, "getMediaProjection failed"); stopSelf(); return START_NOT_STICKY }
        projection = mp
        val t = HandlerThread("probe", Process.THREAD_PRIORITY_URGENT_DISPLAY).also { it.start() }
        thread = t
        val hd = Handler(t.looper); handler = hd
        mp.registerCallback(object : MediaProjection.Callback() {
            override fun onStop() { hd.post { finish("projection stopped") } }
        }, hd)

        val ir = ImageReader.newInstance(w, h, PixelFormat.RGBA_8888, 4)
        reader = ir
        ir.setOnImageAvailableListener({ rd ->
            while (true) {
                val img = try { rd.acquireNextImage() } catch (e: IllegalStateException) { null } ?: break
                val rx = System.nanoTime()
                val p = img.planes[0]
                val buf = p.buffer
                val rs = p.rowStride; val ps = p.pixelStride
                var sum = 0L
                for (y in y0 until y1) {
                    var o = y * rs + x0 * ps
                    for (x in x0 until x1) {
                        sum += (buf.get(o).toInt() and 255) + 2 * (buf.get(o + 1).toInt() and 255) + (buf.get(o + 2).toInt() and 255)
                        o += ps
                    }
                }
                val luma = sum / (4.0 * (x1 - x0) * (y1 - y0))
                rows.append(img.timestamp).append(',').append(rx).append(',').append("%.1f".format(luma)).append('\n')
                frames++
                img.close()
            }
        }, hd)
        display = mp.createVirtualDisplay("swag-probe", w, h, 160, DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
            ir.surface, null, hd)
        Log.i(TAG, "probe started: ${w}x$h region $x0,$y0-$x1,$y1 for $secs s -> $out")
        hd.postDelayed({ finish("time up") }, secs * 1000L)
        return START_NOT_STICKY
    }

    private fun finish(why: String) {
        if (stopped) return
        stopped = true
        val hd = handler
        val work = Runnable {
            display?.release(); reader?.close(); projection?.stop()
            val f = File(getExternalFilesDir(null), out)
            f.writeText(rows.toString())
            Log.i(TAG, "probe done ($why): $frames frames -> ${f.absolutePath}")
            thread?.quitSafely()
            stopForeground(STOP_FOREGROUND_REMOVE)
            stopSelf()
        }
        if (hd != null && Thread.currentThread() != hd.looper.thread) hd.post(work) else work.run()
    }
}
