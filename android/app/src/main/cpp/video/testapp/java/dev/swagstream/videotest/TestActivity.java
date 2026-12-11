package dev.swagstream.videotest;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;

/** swagstream video test: a SurfaceView (like the real client) fed by the native swagvideo path. */
public class TestActivity extends Activity implements SurfaceHolder.Callback {
    static { System.loadLibrary("swvtest"); }

    static native String nativeRun(Surface surface, String args, String dir);
    static native void nativeStop();

    private Thread worker;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        String args = getIntent().getStringExtra("args");
        if (args == null) args = "";
        float bright = 0.05f;
        for (String kv : args.split(" ")) if (kv.startsWith("bright=")) bright = Float.parseFloat(kv.substring(7));
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.screenBrightness = bright;            // OLED rule: dim; brightness is not what we measure
        lp.preferMinimalPostProcessing = true;
        getWindow().setAttributes(lp);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);  // only while a run is active
        SurfaceView sv = new SurfaceView(this);
        sv.getHolder().addCallback(this);
        setContentView(sv);
        getWindow().setDecorFitsSystemWindows(false);
        lp = getWindow().getAttributes();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        getWindow().setAttributes(lp);
        android.view.WindowInsetsController ic = getWindow().getInsetsController();
        if (ic != null) {
            ic.hide(android.view.WindowInsets.Type.systemBars());
            ic.setSystemBarsBehavior(android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        }
        this.args = args;
    }

    private String args;

    @Override public void surfaceCreated(SurfaceHolder h) {}

    @Override public void surfaceChanged(SurfaceHolder h, int f, int w, int hh) {
        if (worker != null && worker.isAlive()) return;
        Log.i("swvtest", "surfaceChanged " + w + "x" + hh + ", starting run");
        final Surface s = h.getSurface();
        final String dir = getExternalFilesDir(null).getAbsolutePath();
        worker = new Thread(() -> {
            String r = nativeRun(s, args, dir);
            if (r.startsWith("aborted")) { Log.i("swvtest", "run aborted (surface lost), will restart"); return; }
            Log.i("swvtest", "RESULT " + r);
            runOnUiThread(this::finish);
        }, "swv-feed");
        worker.start();
    }

    @Override public void surfaceDestroyed(SurfaceHolder h) {
        nativeStop();
        if (worker != null) try { worker.join(); } catch (InterruptedException ignored) {}
        worker = null;
        Log.i("swvtest", "surfaceDestroyed");
    }
}
