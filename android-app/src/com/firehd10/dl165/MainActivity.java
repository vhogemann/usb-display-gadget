/*
 * MainActivity.java — Fullscreen Android 11 DisplayLink receiver + USB mode toggle.
 *
 * Keeps the screen awake with 4-way sensor rotation, hands the SurfaceView's
 * native Surface directly to our C11 NDK decoder/renderer (`libdl165_android.so`),
 * and provides a hideable HUD with:
 *   - Top-left: live resolution / FPS / USB mode status pill
 *   - Top-right: one-tap USB mode & Auto-Rotate toggle buttons:
 *       * "DL-165"   -> real plug-and-play DisplayLink DL-165 (`17e9:02ee`)
 *       * "GUD"      -> mainline Linux 5.13+ GUD display (`1d50:614d`)
 *       * "Test"     -> safe test gadget (`1d6b:0165`) for `dl165-host-sim`
 *       * "ADB"      -> restore normal Amazon USB ADB (`1949:0288`)
 *       * "Auto-Rot" -> unlock/lock 4-way rotation + debounced EDID switch
 *   - Bottom-center: translucent Brightness (hardware backlight) & Contrast
 *     (65,536-entry RGB565 LUT) slider panel with a Reset button.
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
import android.text.TextUtils;
import android.view.Gravity;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class MainActivity extends Activity implements SurfaceHolder.Callback {

    static {
        System.loadLibrary("dl165_android");
    }

    /* Native JNI methods implemented in android-app/jni/jni_bridge.c. */
    private native void nativeStart(Surface surface, String host, int port);
    private native void nativeStop();
    private native String nativeGetStatus();
    private native void nativeSetContrast(int percent);
    private native void nativeRequestRedraw();

    /* Localhost DisplayLink stream bridge and USB mode-switch helper ports. */
    private static final String DEFAULT_HOST = "127.0.0.1";
    private static final int STREAM_PORT = 5565;
    private static final int CTL_PORT = 5566;

    private static final String PREFS_NAME = "dl165_prefs";
    private static final String PREF_AUTO_ROTATE = "auto_rotate";
    private static final String PREF_BRIGHTNESS_PCT = "brightness_pct";
    private static final String PREF_CONTRAST_PCT = "contrast_pct";

    private static final int BRIGHTNESS_MIN = 5;
    private static final int BRIGHTNESS_MAX = 100;
    private static final int CONTRAST_MIN = 50;
    private static final int CONTRAST_MAX = 200;
    private static final long ORIENT_DEBOUNCE_MS = 900L;
    private static final long ORIENT_RESUME_SYNC_MS = 400L;

    private SharedPreferences prefs;

    private TextView statusBanner;
    private LinearLayout modeBar;
    private LinearLayout controlsPanel;
    private Button btnUdl;
    private Button btnGud;
    private Button btnTest;
    private Button btnAdb;
    private Button btnAutoRot;

    private static final String[] RES_PRESETS = {
            "1280x800", "1600x900", "1920x1080", "1920x1200"
    };
    private final Button[] resButtons = new Button[RES_PRESETS.length];
    private String currentRes = "1280x800";

    private SeekBar seekBrightness;
    private TextView tvBrightnessVal;
    private SeekBar seekContrast;
    private TextView tvContrastVal;

    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService ctlExecutor = Executors.newSingleThreadExecutor();

    private boolean showHud = true;
    private String currentMode = "unknown";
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
            if (statusBanner != null) {
                statusBanner.setText(nativeGetStatus() + "  [" + currentMode.toUpperCase() + "]");
            }
            uiHandler.postDelayed(this, 500);
        }
    };

    private String getWindowOrientName(Configuration cfg) {
        return (cfg.orientation == Configuration.ORIENTATION_PORTRAIT) ? "portrait" : "landscape";
    }

    private Button makeTopButton(String label) {
        Button btn = new Button(this);
        btn.setText(label);
        btn.setAllCaps(false);
        btn.setTextSize(14f);
        btn.setTextColor(Color.WHITE);
        btn.setPadding(18, 14, 18, 14);
        btn.setMinimumHeight(68);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.setMargins(8, 0, 0, 0);
        btn.setLayoutParams(lp);
        return btn;
    }

    private Button makeModeButton(String label, final String cmd) {
        Button btn = makeTopButton(label);
        btn.setOnClickListener(v -> {
            btn.setAlpha(0.6f);
            sendCtlCommand(cmd, false);
        });
        return btn;
    }

    private void updateButtonHighlights(String mode) {
        currentMode = mode;
        if (btnUdl != null) {
            btnUdl.setAlpha(1.0f);
            btnGud.setAlpha(1.0f);
            btnTest.setAlpha(1.0f);
            btnAdb.setAlpha(1.0f);
            btnUdl.setBackgroundColor("udl".equals(mode)  ? 0xDD1E8E3E : 0xAA2A2A2A);
            btnGud.setBackgroundColor("gud".equals(mode)  ? 0xDD00897B : 0xAA2A2A2A);
            btnTest.setBackgroundColor("test".equals(mode) ? 0xDD1A73E8 : 0xAA2A2A2A);
            btnAdb.setBackgroundColor("adb".equals(mode)  ? 0xDD7B1FA2 : 0xAA2A2A2A);
        }
        if (btnAutoRot != null) {
            btnAutoRot.setAlpha(1.0f);
            btnAutoRot.setBackgroundColor(autoRotate ? 0xDD1E8E3E : 0xAA2A2A2A);
        }
        updateResHighlights(currentRes);
    }

    private void updateResHighlights(String res) {
        currentRes = res;
        for (int i = 0; i < RES_PRESETS.length; i++) {
            Button b = resButtons[i];
            if (b != null) {
                b.setAlpha(1.0f);
                b.setBackgroundColor(RES_PRESETS[i].equals(res) ? 0xDD00897B : 0xAA2A2A2A);
            }
        }
    }

    private void applyAutoRotateState() {
        setRequestedOrientation(autoRotate
                ? ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR
                : ActivityInfo.SCREEN_ORIENTATION_LOCKED);
        if (!autoRotate) {
            pendingOrientTarget = null;
            uiHandler.removeCallbacks(orientSyncRunnable);
        }
        updateButtonHighlights(currentMode);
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
            int clamped = Math.max(BRIGHTNESS_MIN, Math.min(BRIGHTNESS_MAX, pct));
            lp.screenBrightness = clamped / 100.0f;
        }
        getWindow().setAttributes(lp);
    }

    private void updateBrightnessLabel(int pct) {
        if (tvBrightnessVal == null) return;
        tvBrightnessVal.setText((pct < 0) ? "Auto" : (pct + "%"));
    }

    private void updateContrastLabel(int pct) {
        if (tvContrastVal == null) return;
        tvContrastVal.setText(pct + "%");
    }

    private void sendCtlCommand(final String cmd, final boolean checkOrientAfter) {
        ctlExecutor.execute(() -> {
            String resultMode = currentMode;
            String resultOrient = daemonOrient;
            String resultRes = currentRes;
            boolean gotOrient = false;
            boolean gotRes = false;
            try (Socket s = new Socket()) {
                s.connect(new InetSocketAddress(DEFAULT_HOST, CTL_PORT), 1500);
                s.setSoTimeout(6000);
                OutputStream out = s.getOutputStream();
                out.write((cmd + "\n").getBytes(StandardCharsets.US_ASCII));
                out.flush();
                BufferedReader in = new BufferedReader(
                        new InputStreamReader(s.getInputStream(), StandardCharsets.US_ASCII));
                String line = in.readLine();
                if (line != null && (line.startsWith("OK ") || line.startsWith("ERR "))) {
                    String[] parts = line.trim().split("\\s+");
                    if (parts.length >= 2) {
                        resultMode = parts[1];
                    }
                    if (parts.length >= 3) {
                        resultOrient = parts[2];
                        gotOrient = true;
                    }
                    if (parts.length >= 4) {
                        resultRes = parts[3];
                        gotRes = true;
                    }
                }
            } catch (Exception e) {
                resultMode = "no-ctl";
            }
            final String finalMode = resultMode;
            final String finalOrient = resultOrient;
            final String finalRes = resultRes;
            final boolean finalGotOrient = gotOrient;
            final boolean finalGotRes = gotRes;
            uiHandler.post(() -> {
                if (finalGotOrient) {
                    daemonOrient = finalOrient;
                    daemonOrientKnown = true;
                }
                if (finalGotRes) {
                    currentRes = finalRes;
                }
                updateButtonHighlights(finalMode);
                if (checkOrientAfter && autoRotate && finalGotOrient) {
                    String winOrient = getWindowOrientName(getResources().getConfiguration());
                    if (!winOrient.equals(finalOrient)) {
                        scheduleOrientSync(winOrient, ORIENT_RESUME_SYNC_MS);
                    }
                }
            });
        });
    }

    private LinearLayout buildSliderRow(String labelText,
                                        int maxProgress,
                                        int initialProgress,
                                        TextView valueOut,
                                        SeekBar.OnSeekBarChangeListener listener) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        rowLp.setMargins(0, 6, 0, 6);
        row.setLayoutParams(rowLp);

        TextView label = new TextView(this);
        label.setText(labelText);
        label.setTextColor(Color.WHITE);
        label.setTextSize(14f);
        label.setWidth(140);
        row.addView(label);

        SeekBar bar = new SeekBar(this);
        bar.setMax(maxProgress);
        bar.setProgress(initialProgress);
        LinearLayout.LayoutParams barLp = new LinearLayout.LayoutParams(380, LinearLayout.LayoutParams.WRAP_CONTENT);
        barLp.setMargins(8, 0, 12, 0);
        bar.setLayoutParams(barLp);
        bar.setOnSeekBarChangeListener(listener);
        row.addView(bar);

        valueOut.setTextColor(Color.WHITE);
        valueOut.setTextSize(14f);
        valueOut.setGravity(Gravity.END);
        valueOut.setWidth(84);
        row.addView(valueOut);

        if ("Brightness".equals(labelText)) {
            seekBrightness = bar;
        } else {
            seekContrast = bar;
        }
        return row;
    }

    private LinearLayout buildResolutionRow() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        rowLp.setMargins(0, 12, 0, 0);
        row.setLayoutParams(rowLp);

        TextView label = new TextView(this);
        label.setText("Resolution");
        label.setTextColor(Color.WHITE);
        label.setTextSize(14f);
        label.setWidth(140);
        row.addView(label);

        for (int i = 0; i < RES_PRESETS.length; i++) {
            final String preset = RES_PRESETS[i];
            Button btn = new Button(this);
            btn.setText(preset.replace("x", "×"));
            btn.setAllCaps(false);
            btn.setTextSize(13f);
            btn.setTextColor(Color.WHITE);
            btn.setPadding(16, 10, 16, 10);
            btn.setMinimumHeight(56);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            lp.setMargins(8, 0, 0, 0);
            btn.setLayoutParams(lp);
            btn.setOnClickListener(v -> {
                btn.setAlpha(0.6f);
                sendCtlCommand("res_" + preset, false);
            });
            resButtons[i] = btn;
            row.addView(btn);
        }
        updateResHighlights(currentRes);
        return row;
    }

    private LinearLayout buildControlsPanel() {
        LinearLayout outer = new LinearLayout(this);
        outer.setOrientation(LinearLayout.VERTICAL);
        outer.setGravity(Gravity.CENTER_HORIZONTAL);
        outer.setBackgroundColor(0xCC141414);
        outer.setPadding(28, 16, 28, 16);
        /* Consume touches so slider drags / preset taps do not dismiss the HUD. */
        outer.setClickable(true);

        LinearLayout panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.HORIZONTAL);
        panel.setGravity(Gravity.CENTER_VERTICAL);

        LinearLayout sliders = new LinearLayout(this);
        sliders.setOrientation(LinearLayout.VERTICAL);

        tvBrightnessVal = new TextView(this);
        int initBrightProgress = (brightnessPct < 0) ? 45 : (brightnessPct - BRIGHTNESS_MIN);
        sliders.addView(buildSliderRow(
                "Brightness",
                BRIGHTNESS_MAX - BRIGHTNESS_MIN,
                initBrightProgress,
                tvBrightnessVal,
                new SeekBar.OnSeekBarChangeListener() {
                    @Override
                    public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                        if (!fromUser) return;
                        brightnessPct = progress + BRIGHTNESS_MIN;
                        applyBrightness(brightnessPct);
                        updateBrightnessLabel(brightnessPct);
                    }

                    @Override
                    public void onStartTrackingTouch(SeekBar bar) { }

                    @Override
                    public void onStopTrackingTouch(SeekBar bar) {
                        prefs.edit().putInt(PREF_BRIGHTNESS_PCT, brightnessPct).apply();
                    }
                }));
        updateBrightnessLabel(brightnessPct);

        tvContrastVal = new TextView(this);
        int initContrastProgress = contrastPct - CONTRAST_MIN;
        sliders.addView(buildSliderRow(
                "Contrast",
                CONTRAST_MAX - CONTRAST_MIN,
                initContrastProgress,
                tvContrastVal,
                new SeekBar.OnSeekBarChangeListener() {
                    @Override
                    public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                        if (!fromUser) return;
                        contrastPct = progress + CONTRAST_MIN;
                        nativeSetContrast(contrastPct);
                        updateContrastLabel(contrastPct);
                    }

                    @Override
                    public void onStartTrackingTouch(SeekBar bar) { }

                    @Override
                    public void onStopTrackingTouch(SeekBar bar) {
                        prefs.edit().putInt(PREF_CONTRAST_PCT, contrastPct).apply();
                    }
                }));
        updateContrastLabel(contrastPct);

        panel.addView(sliders);

        Button btnReset = new Button(this);
        btnReset.setText("Reset");
        btnReset.setAllCaps(false);
        btnReset.setTextSize(14f);
        btnReset.setTextColor(Color.WHITE);
        btnReset.setBackgroundColor(0xAA2A2A2A);
        btnReset.setPadding(24, 14, 24, 14);
        btnReset.setMinimumHeight(64);
        LinearLayout.LayoutParams resetLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        resetLp.setMargins(24, 0, 0, 0);
        btnReset.setLayoutParams(resetLp);
        btnReset.setOnClickListener(v -> {
            brightnessPct = -1;
            contrastPct = 100;
            applyBrightness(brightnessPct);
            updateBrightnessLabel(brightnessPct);
            if (seekBrightness != null) {
                seekBrightness.setProgress(45);
            }
            nativeSetContrast(contrastPct);
            updateContrastLabel(contrastPct);
            if (seekContrast != null) {
                seekContrast.setProgress(100 - CONTRAST_MIN);
            }
            prefs.edit()
                    .putInt(PREF_BRIGHTNESS_PCT, brightnessPct)
                    .putInt(PREF_CONTRAST_PCT, contrastPct)
                    .apply();
        });
        panel.addView(btnReset);

        outer.addView(panel);
        outer.addView(buildResolutionRow());
        return outer;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        /* Keep the tablet screen awake while acting as an external monitor. */
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        autoRotate = prefs.getBoolean(PREF_AUTO_ROTATE, true);
        brightnessPct = prefs.getInt(PREF_BRIGHTNESS_PCT, -1);
        contrastPct = Math.max(CONTRAST_MIN, Math.min(CONTRAST_MAX,
                prefs.getInt(PREF_CONTRAST_PCT, 100)));

        /* Apply persisted backlight & contrast before the first frame arrives. */
        applyBrightness(brightnessPct);
        nativeSetContrast(contrastPct);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        SurfaceView surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        root.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        /* Subtle translucent HUD pill in the top-left corner (tap screen to hide). */
        statusBanner = new TextView(this);
        statusBanner.setTextColor(Color.WHITE);
        statusBanner.setBackgroundColor(0x99000000);
        statusBanner.setTextSize(13f);
        statusBanner.setSingleLine(true);
        statusBanner.setEllipsize(TextUtils.TruncateAt.END);
        statusBanner.setPadding(18, 12, 18, 12);
        statusBanner.setText("DL-165 USB Display — starting...");

        FrameLayout.LayoutParams hudParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.START);
        hudParams.setMargins(24, 48, 24, 16);
        root.addView(statusBanner, hudParams);

        /* Top-right compact USB mode & Auto-Rotate bar (fits cleanly in 1200 px portrait). */
        modeBar = new LinearLayout(this);
        modeBar.setOrientation(LinearLayout.HORIZONTAL);
        btnUdl  = makeModeButton("DL-165", "udl");
        btnGud  = makeModeButton("GUD",    "gud");
        btnTest = makeModeButton("Test",   "test");
        btnAdb  = makeModeButton("ADB",    "adb");
        btnAutoRot = makeTopButton("Auto-Rot");
        btnAutoRot.setOnClickListener(v -> {
            autoRotate = !autoRotate;
            prefs.edit().putBoolean(PREF_AUTO_ROTATE, autoRotate).apply();
            applyAutoRotateState();
            if (autoRotate) {
                scheduleOrientSync(getWindowOrientName(getResources().getConfiguration()),
                        ORIENT_RESUME_SYNC_MS);
            }
        });
        modeBar.addView(btnUdl);
        modeBar.addView(btnGud);
        modeBar.addView(btnTest);
        modeBar.addView(btnAdb);
        modeBar.addView(btnAutoRot);

        FrameLayout.LayoutParams barParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.END);
        barParams.setMargins(24, 42, 24, 16);
        root.addView(modeBar, barParams);

        /* Bottom-center Brightness & Contrast controls panel. */
        controlsPanel = buildControlsPanel();
        FrameLayout.LayoutParams ctlParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        ctlParams.setMargins(24, 16, 24, 48);
        root.addView(controlsPanel, ctlParams);

        applyAutoRotateState();
        updateButtonHighlights("unknown");

        root.setOnClickListener(v -> {
            showHud = !showHud;
            int vis = showHud ? View.VISIBLE : View.GONE;
            statusBanner.setVisibility(vis);
            modeBar.setVisibility(vis);
            controlsPanel.setVisibility(vis);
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
        ctlExecutor.shutdownNow();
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
