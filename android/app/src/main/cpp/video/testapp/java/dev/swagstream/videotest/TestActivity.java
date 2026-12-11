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
public class TestActivity extends Activity implements SurfaceHolder.Callback2 {
    static { System.loadLibrary("swvtest"); }

    static native String nativeRun(Surface surface, String args, String dir);
    static native void nativeStop();

    private Thread worker;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        String args = getIntent().getStringExtra("args");
        if (args == null) args = "";
        // Default: the user's own brightness (the owner watches runs; HDR tests need the real panel level).
        // Dimming only on explicit opt-in for unattended soak runs: dim=1, never with hdr=1. bright=<0..1> = explicit test level.
        float bright = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
        boolean hdr = false, dim = false;
        for (String kv : args.split(" ")) {
            if (kv.equals("dim=1")) { bright = 0.05f; dim = true; }
            else if (kv.startsWith("bright=")) bright = Float.parseFloat(kv.substring(7));
            else if (kv.equals("hdr=1")) hdr = true;
        }
        if (hdr && dim) bright = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;  // explicit bright= stays (HDR brightness tests)
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.screenBrightness = bright;
        lp.preferMinimalPostProcessing = true;
        getWindow().setAttributes(lp);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);  // only while a run is active
        // portrait=1: the panel's native orientation (front-buffer experiment: no layer rotation allowed).
        // takesurface=1: render into the activity window's own surface (the only app layer) instead of a SurfaceView.
        boolean portrait = false, take = false;
        for (String kv : args.split(" ")) {
            if (kv.equals("portrait=1")) portrait = true;
            else if (kv.equals("takesurface=1")) take = true;
        }
        if (portrait) setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
        if (take) {
            getWindow().takeSurface(this);
        } else {
            SurfaceView sv = new SurfaceView(this);
            sv.getHolder().addCallback(this);
            setContentView(sv);
        }
        getWindow().setDecorFitsSystemWindows(false);
        lp = getWindow().getAttributes();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        getWindow().setAttributes(lp);
        android.view.WindowInsetsController ic = take ? null : getWindow().getInsetsController();  // no decor view with takeSurface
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

    @Override public void surfaceRedrawNeeded(SurfaceHolder h) {}

    @Override public void surfaceDestroyed(SurfaceHolder h) {
        nativeStop();
        if (worker != null) try { worker.join(); } catch (InterruptedException ignored) {}
        worker = null;
        Log.i("swvtest", "surfaceDestroyed");
    }
}
