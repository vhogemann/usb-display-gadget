/*
 * MainActivity.java — Fullscreen Android 11 DisplayLink receiver + USB mode toggle.
 *
 * Keeps the screen awake in landscape fullscreen mode, hands the SurfaceView's
 * native Surface directly to our C11 NDK decoder/renderer (`libdl165_android.so`),
 * and provides a hideable top HUD with one-tap USB gadget mode buttons:
 *   - "USB Display" -> real plug-and-play DisplayLink DL-165 (`17e9:02ee`)
 *   - "Test Mode"   -> safe test gadget (`1d6b:0165`) for `dl165-host-sim`
 *   - "USB ADB"     -> restore normal Amazon USB ADB (`1949:0288`)
 *
 * Tap anywhere on the display surface to hide/show the HUD for pure fullscreen.
 */

package com.firehd10.dl165;

import android.app.Activity;
import android.graphics.Color;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;

public class MainActivity extends Activity implements SurfaceHolder.Callback {

    static {
        System.loadLibrary("dl165_android");
    }

    /* Native JNI methods implemented in android-app/jni/jni_bridge.c. */
    private native void nativeStart(Surface surface, String host, int port);
    private native void nativeStop();
    private native String nativeGetStatus();

    /* Localhost DisplayLink stream bridge and USB mode-switch helper ports. */
    private static final String DEFAULT_HOST = "127.0.0.1";
    private static final int STREAM_PORT = 5565;
    private static final int CTL_PORT = 5566;

    private TextView statusBanner;
    private LinearLayout modeBar;
    private Button btnUdl;
    private Button btnTest;
    private Button btnAdb;

    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private boolean showHud = true;
    private String currentMode = "unknown";

    private final Runnable statusPoller = new Runnable() {
        @Override
        public void run() {
            if (statusBanner != null) {
                statusBanner.setText(nativeGetStatus() + "  [" + currentMode.toUpperCase() + "]");
            }
            uiHandler.postDelayed(this, 500);
        }
    };

    private Button makeModeButton(String label, final String cmd) {
        Button btn = new Button(this);
        btn.setText(label);
        btn.setAllCaps(false);
        btn.setTextSize(15f);
        btn.setTextColor(Color.WHITE);
        btn.setPadding(30, 18, 30, 18);
        btn.setMinimumHeight(72);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.setMargins(12, 0, 0, 0);
        btn.setLayoutParams(lp);
        btn.setOnClickListener(v -> {
            btn.setAlpha(0.6f);
            sendCtlCommand(cmd);
        });
        return btn;
    }

    private void updateButtonHighlights(String mode) {
        currentMode = mode;
        if (btnUdl == null) return;
        btnUdl.setAlpha(1.0f);
        btnTest.setAlpha(1.0f);
        btnAdb.setAlpha(1.0f);
        btnUdl.setBackgroundColor("udl".equals(mode)  ? 0xDD1E8E3E : 0xAA2A2A2A);
        btnTest.setBackgroundColor("test".equals(mode) ? 0xDD1A73E8 : 0xAA2A2A2A);
        btnAdb.setBackgroundColor("adb".equals(mode)  ? 0xDD7B1FA2 : 0xAA2A2A2A);
    }

    private void sendCtlCommand(final String cmd) {
        new Thread(() -> {
            String resultMode = currentMode;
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
                    resultMode = line.substring(line.indexOf(' ') + 1).trim();
                }
            } catch (Exception e) {
                resultMode = "no-ctl";
            }
            final String finalMode = resultMode;
            uiHandler.post(() -> updateButtonHighlights(finalMode));
        }).start();
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        /* Keep the tablet screen awake while acting as an external monitor. */
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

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
        statusBanner.setTextSize(14f);
        statusBanner.setPadding(20, 12, 20, 12);
        statusBanner.setText("DL-165 USB Display — starting...");

        FrameLayout.LayoutParams hudParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.START);
        hudParams.setMargins(24, 56, 24, 16);
        root.addView(statusBanner, hudParams);

        /* Top-right one-tap USB mode switcher bar (below status-bar edge so taps never miss). */
        modeBar = new LinearLayout(this);
        modeBar.setOrientation(LinearLayout.HORIZONTAL);
        btnUdl  = makeModeButton("USB Display", "udl");
        btnTest = makeModeButton("Test Mode",   "test");
        btnAdb  = makeModeButton("USB ADB",     "adb");
        modeBar.addView(btnUdl);
        modeBar.addView(btnTest);
        modeBar.addView(btnAdb);
        updateButtonHighlights("unknown");

        FrameLayout.LayoutParams barParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.END);
        barParams.setMargins(24, 48, 24, 16);
        root.addView(modeBar, barParams);

        root.setOnClickListener(v -> {
            showHud = !showHud;
            int vis = showHud ? View.VISIBLE : View.GONE;
            statusBanner.setVisibility(vis);
            modeBar.setVisibility(vis);
            enterImmersiveFullscreen();
        });

        setContentView(root);
        enterImmersiveFullscreen();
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
        sendCtlCommand("status");
    }

    @Override
    protected void onPause() {
        uiHandler.removeCallbacks(statusPoller);
        super.onPause();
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
        /* ANativeWindow_setBuffersGeometry handles scaling from DL-165 mode -> panel. */
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        nativeStop();
    }
}
