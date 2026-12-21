/*
 * MainActivity.java — Fullscreen Android 11 USB Display receiver Activity.
 *
 * Coordinates:
 *   - Native NDK RGB565 decoder/renderer (`libdl165_android.so` via SurfaceView)
 *   - `HudOverlay` (status pill, USB mode bar, brightness/contrast/resolution HUD)
 *   - `CtlClient` (localhost `:5566` USB gadget mode & EDID orientation switcher)
 *   - 4-way sensor rotation with debounced EDID orientation sync & persisted prefs
 *
 * Tap anywhere on the display surface to hide/show the HUD for pure fullscreen.
 */

package com.firehd10.dl165;

import android.app.Activity;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.res.Configuration;
import android.graphics.Color;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;

public class MainActivity extends Activity implements SurfaceHolder.Callback, HudOverlay.Listener {

    static {
        System.loadLibrary("dl165_android");
    }

    /* Native JNI methods implemented in android-app/jni/jni_bridge.c. */
    private native void nativeStart(Surface surface, String host, int port);
    private native void nativeStop();
    private native String nativeGetStatus();
    private native void nativeSetContrast(int percent);
    private native void nativeRequestRedraw();

    /* Localhost DisplayLink/GUD stream bridge and USB mode-switch helper ports. */
    private static final String DEFAULT_HOST = "127.0.0.1";
    private static final int STREAM_PORT = 5565;
    private static final int CTL_PORT = 5566;

    private static final String PREFS_NAME = "dl165_prefs";
    private static final String PREF_AUTO_ROTATE = "auto_rotate";
    private static final String PREF_BRIGHTNESS_PCT = "brightness_pct";
    private static final String PREF_CONTRAST_PCT = "contrast_pct";

    private static final long ORIENT_DEBOUNCE_MS = 900L;
    private static final long ORIENT_RESUME_SYNC_MS = 400L;

    private SharedPreferences prefs;
    private HudOverlay hud;
    private CtlClient ctlClient;

    private final Handler uiHandler = new Handler(Looper.getMainLooper());

    private boolean showHud = true;
    private String currentMode = "unknown";
    private String currentRes = "1280x800";
    private String daemonOrient = "landscape";
    private boolean daemonOrientKnown = false;

    private boolean autoRotate = true;
    private int brightnessPct = -1; /* -1 = system default (BRIGHTNESS_OVERRIDE_NONE) */
    private int contrastPct = 100;

    private String pendingOrientTarget = null;
    private final Runnable orientSyncRunnable = new Runnable() {
        @Override
        public void run() {
            final String target = pendingOrientTarget;
            pendingOrientTarget = null;
            if (!autoRotate || target == null) {
                return;
            }
            if (daemonOrientKnown && target.equals(daemonOrient)) {
                return;
            }
            String cmd = "portrait".equals(target) ? "orient_portrait" : "orient_landscape";
            sendCtlCommand(cmd, false);
        }
    };

    private final Runnable statusPoller = new Runnable() {
        @Override
        public void run() {
            if (hud != null) {
                hud.setStatusText(nativeGetStatus() + "  [" + currentMode.toUpperCase() + "]");
            }
            uiHandler.postDelayed(this, 500);
        }
    };

    private String getWindowOrientName(Configuration cfg) {
        return (cfg.orientation == Configuration.ORIENTATION_PORTRAIT) ? "portrait" : "landscape";
    }

    private void applyAutoRotateState() {
        setRequestedOrientation(autoRotate
                ? ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR
                : ActivityInfo.SCREEN_ORIENTATION_LOCKED);
        if (!autoRotate) {
            pendingOrientTarget = null;
            uiHandler.removeCallbacks(orientSyncRunnable);
        }
        if (hud != null) {
            hud.updateHighlights(currentMode, autoRotate, currentRes);
        }
    }

    private void scheduleOrientSync(String targetOrient, long delayMs) {
        if (!autoRotate) {
            return;
        }
        if (daemonOrientKnown && targetOrient.equals(daemonOrient)) {
            pendingOrientTarget = null;
            uiHandler.removeCallbacks(orientSyncRunnable);
            return;
        }
        pendingOrientTarget = targetOrient;
        uiHandler.removeCallbacks(orientSyncRunnable);
        uiHandler.postDelayed(orientSyncRunnable, delayMs);
    }

    private void applyBrightness(int pct) {
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        if (pct < 0) {
            lp.screenBrightness = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
        } else {
            int clamped = Math.max(HudOverlay.BRIGHTNESS_MIN,
                    Math.min(HudOverlay.BRIGHTNESS_MAX, pct));
            lp.screenBrightness = clamped / 100.0f;
        }
        getWindow().setAttributes(lp);
    }

    private void sendCtlCommand(final String cmd, final boolean checkOrientAfter) {
        ctlClient.send(cmd, currentMode, daemonOrient, currentRes, resp -> {
            currentMode = resp.mode;
            if (resp.hasOrient) {
                daemonOrient = resp.orient;
                daemonOrientKnown = true;
            }
            if (resp.hasRes) {
                currentRes = resp.res;
            }
            if (hud != null) {
                hud.updateHighlights(currentMode, autoRotate, currentRes);
            }
            if (checkOrientAfter && autoRotate && resp.hasOrient) {
                String winOrient = getWindowOrientName(getResources().getConfiguration());
                if (!winOrient.equals(resp.orient)) {
                    scheduleOrientSync(winOrient, ORIENT_RESUME_SYNC_MS);
                }
            }
        });
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        /* Keep the tablet screen awake while acting as an external monitor. */
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        autoRotate = prefs.getBoolean(PREF_AUTO_ROTATE, true);
        brightnessPct = prefs.getInt(PREF_BRIGHTNESS_PCT, -1);
        contrastPct = Math.max(HudOverlay.CONTRAST_MIN, Math.min(HudOverlay.CONTRAST_MAX,
                prefs.getInt(PREF_CONTRAST_PCT, 100)));

        /* Apply persisted backlight & contrast before the first frame arrives. */
        applyBrightness(brightnessPct);
        nativeSetContrast(contrastPct);

        ctlClient = new CtlClient(DEFAULT_HOST, CTL_PORT, uiHandler);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        SurfaceView surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        root.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        hud = new HudOverlay(this, root, brightnessPct, contrastPct, this);

        applyAutoRotateState();
        hud.updateHighlights("unknown", autoRotate, currentRes);

        root.setOnClickListener(v -> {
            showHud = !showHud;
            hud.setVisible(showHud);
            enterImmersiveFullscreen();
        });

        setContentView(root);
        enterImmersiveFullscreen();
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        enterImmersiveFullscreen();
        scheduleOrientSync(getWindowOrientName(newConfig), ORIENT_DEBOUNCE_MS);
        nativeRequestRedraw();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            enterImmersiveFullscreen();
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        uiHandler.post(statusPoller);
        sendCtlCommand("status", true);
    }

    @Override
    protected void onPause() {
        uiHandler.removeCallbacks(statusPoller);
        uiHandler.removeCallbacks(orientSyncRunnable);
        pendingOrientTarget = null;
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        uiHandler.removeCallbacks(statusPoller);
        uiHandler.removeCallbacks(orientSyncRunnable);
        ctlClient.shutdown();
        super.onDestroy();
    }

    @SuppressWarnings("deprecation")
    private void enterImmersiveFullscreen() {
        View decor = getWindow().getDecorView();
        decor.setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    /* --- HudOverlay.Listener --- */

    @Override
    public void onModeCommand(String cmd) {
        sendCtlCommand(cmd, false);
    }

    @Override
    public void onResolutionSelected(String preset) {
        sendCtlCommand("res_" + preset, false);
    }

    @Override
    public void onAutoRotateToggled() {
        autoRotate = !autoRotate;
        prefs.edit().putBoolean(PREF_AUTO_ROTATE, autoRotate).apply();
        applyAutoRotateState();
        if (autoRotate) {
            scheduleOrientSync(getWindowOrientName(getResources().getConfiguration()),
                    ORIENT_RESUME_SYNC_MS);
        }
    }

    @Override
    public void onBrightnessChanged(int pct) {
        brightnessPct = pct;
        applyBrightness(brightnessPct);
    }

    @Override
    public void onBrightnessCommitted() {
        prefs.edit().putInt(PREF_BRIGHTNESS_PCT, brightnessPct).apply();
    }

    @Override
    public void onContrastChanged(int pct) {
        contrastPct = pct;
        nativeSetContrast(contrastPct);
    }

    @Override
    public void onContrastCommitted() {
        prefs.edit().putInt(PREF_CONTRAST_PCT, contrastPct).apply();
    }

    @Override
    public void onControlsReset() {
        brightnessPct = -1;
        contrastPct = 100;
        applyBrightness(brightnessPct);
        nativeSetContrast(contrastPct);
        hud.syncControls(brightnessPct, contrastPct);
        prefs.edit()
                .putInt(PREF_BRIGHTNESS_PCT, brightnessPct)
                .putInt(PREF_CONTRAST_PCT, contrastPct)
                .apply();
    }

    /* --- SurfaceHolder.Callback: hand Surface lifecycle straight to C11 NDK --- */

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        nativeStart(holder.getSurface(), DEFAULT_HOST, STREAM_PORT);
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        /* Force immediate redraw after rotation so static desktops update cleanly. */
        nativeRequestRedraw();
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        nativeStop();
    }
}
