/*
 * HudOverlay.java — Hideable translucent HUD controls for USB Display.
 *
 * Owns the three overlay widgets mounted over the fullscreen SurfaceView:
 *   - Top-left: live resolution / FPS / USB mode status pill
 *   - Top-right: one-tap USB mode (`DL-165`, `GUD`, `Test`, `ADB`) & `Auto-Rot` bar
 *   - Bottom-center: Brightness & Contrast sliders, Reset button, and Resolution presets
 */

package com.firehd10.dl165;

import android.content.Context;
import android.graphics.Color;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.TextView;

final class HudOverlay {

    static final int BRIGHTNESS_MIN = 5;
    static final int BRIGHTNESS_MAX = 100;
    static final int CONTRAST_MIN = 50;
    static final int CONTRAST_MAX = 200;

    static final String[] RES_PRESETS = {
            "1280x800", "1600x900", "1920x1080", "1920x1200"
    };

    interface Listener {
        void onModeCommand(String cmd);
        void onResolutionSelected(String preset);
        void onAutoRotateToggled();
        void onBrightnessChanged(int pct);
        void onBrightnessCommitted();
        void onContrastChanged(int pct);
        void onContrastCommitted();
        void onControlsReset();
    }

    private final Context context;
    private final Listener listener;

    private final TextView statusBanner;
    private final LinearLayout modeBar;
    private final LinearLayout controlsPanel;

    private Button btnUdl;
    private Button btnGud;
    private Button btnTest;
    private Button btnAdb;
    private Button btnAutoRot;
    private final Button[] resButtons = new Button[RES_PRESETS.length];

    private SeekBar seekBrightness;
    private TextView tvBrightnessVal;
    private SeekBar seekContrast;
    private TextView tvContrastVal;

    HudOverlay(Context context,
               FrameLayout root,
               int initialBrightnessPct,
               int initialContrastPct,
               Listener listener) {
        this.context = context;
        this.listener = listener;

        statusBanner = buildStatusBanner();
        FrameLayout.LayoutParams hudParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.START);
        hudParams.setMargins(24, 48, 24, 16);
        root.addView(statusBanner, hudParams);

        modeBar = buildModeBar();
        FrameLayout.LayoutParams barParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.END);
        barParams.setMargins(24, 42, 24, 16);
        root.addView(modeBar, barParams);

        controlsPanel = buildControlsPanel(initialBrightnessPct, initialContrastPct);
        FrameLayout.LayoutParams ctlParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        ctlParams.setMargins(24, 16, 24, 48);
        root.addView(controlsPanel, ctlParams);
    }

    void setStatusText(String text) {
        statusBanner.setText(text);
    }

    void setVisible(boolean visible) {
        int vis = visible ? View.VISIBLE : View.GONE;
        statusBanner.setVisibility(vis);
        modeBar.setVisibility(vis);
        controlsPanel.setVisibility(vis);
    }

    void updateHighlights(String mode, boolean autoRotate, String currentRes) {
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
        for (int i = 0; i < RES_PRESETS.length; i++) {
            Button b = resButtons[i];
            if (b != null) {
                b.setAlpha(1.0f);
                b.setBackgroundColor(RES_PRESETS[i].equals(currentRes) ? 0xDD00897B : 0xAA2A2A2A);
            }
        }
    }

    void syncControls(int brightnessPct, int contrastPct) {
        updateBrightnessLabel(brightnessPct);
        if (seekBrightness != null) {
            seekBrightness.setProgress((brightnessPct < 0) ? 45 : (brightnessPct - BRIGHTNESS_MIN));
        }
        updateContrastLabel(contrastPct);
        if (seekContrast != null) {
            seekContrast.setProgress(contrastPct - CONTRAST_MIN);
        }
    }

    private TextView buildStatusBanner() {
        TextView tv = new TextView(context);
        tv.setTextColor(Color.WHITE);
        tv.setBackgroundColor(0x99000000);
        tv.setTextSize(13f);
        tv.setSingleLine(true);
        tv.setEllipsize(TextUtils.TruncateAt.END);
        tv.setPadding(18, 12, 18, 12);
        tv.setText("DL-165 USB Display — starting...");
        return tv;
    }

    private Button makeTopButton(String label) {
        Button btn = new Button(context);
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
            listener.onModeCommand(cmd);
        });
        return btn;
    }

    private LinearLayout buildModeBar() {
        /* Top-right compact USB mode & Auto-Rotate bar (fits cleanly in 1200 px portrait). */
        LinearLayout bar = new LinearLayout(context);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        btnUdl  = makeModeButton("DL-165", "udl");
        btnGud  = makeModeButton("GUD",    "gud");
        btnTest = makeModeButton("Test",   "test");
        btnAdb  = makeModeButton("ADB",    "adb");
        btnAutoRot = makeTopButton("Auto-Rot");
        btnAutoRot.setOnClickListener(v -> listener.onAutoRotateToggled());
        bar.addView(btnUdl);
        bar.addView(btnGud);
        bar.addView(btnTest);
        bar.addView(btnAdb);
        bar.addView(btnAutoRot);
        return bar;
    }

    private void updateBrightnessLabel(int pct) {
        if (tvBrightnessVal != null) {
            tvBrightnessVal.setText((pct < 0) ? "Auto" : (pct + "%"));
        }
    }

    private void updateContrastLabel(int pct) {
        if (tvContrastVal != null) {
            tvContrastVal.setText(pct + "%");
        }
    }

    private LinearLayout buildSliderRow(String labelText,
                                        int maxProgress,
                                        int initialProgress,
                                        TextView valueOut,
                                        SeekBar.OnSeekBarChangeListener seekListener) {
        LinearLayout row = new LinearLayout(context);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        rowLp.setMargins(0, 6, 0, 6);
        row.setLayoutParams(rowLp);

        TextView label = new TextView(context);
        label.setText(labelText);
        label.setTextColor(Color.WHITE);
        label.setTextSize(14f);
        label.setWidth(140);
        row.addView(label);

        SeekBar bar = new SeekBar(context);
        bar.setMax(maxProgress);
        bar.setProgress(initialProgress);
        LinearLayout.LayoutParams barLp = new LinearLayout.LayoutParams(
                380, LinearLayout.LayoutParams.WRAP_CONTENT);
        barLp.setMargins(8, 0, 12, 0);
        bar.setLayoutParams(barLp);
        bar.setOnSeekBarChangeListener(seekListener);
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
        LinearLayout row = new LinearLayout(context);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        rowLp.setMargins(0, 12, 0, 0);
        row.setLayoutParams(rowLp);

        TextView label = new TextView(context);
        label.setText("Resolution");
        label.setTextColor(Color.WHITE);
        label.setTextSize(14f);
        label.setWidth(140);
        row.addView(label);

        for (int i = 0; i < RES_PRESETS.length; i++) {
            final String preset = RES_PRESETS[i];
            Button btn = new Button(context);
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
                listener.onResolutionSelected(preset);
            });
            resButtons[i] = btn;
            row.addView(btn);
        }
        return row;
    }

    private LinearLayout buildControlsPanel(int initialBrightnessPct, int initialContrastPct) {
        LinearLayout outer = new LinearLayout(context);
        outer.setOrientation(LinearLayout.VERTICAL);
        outer.setGravity(Gravity.CENTER_HORIZONTAL);
        outer.setBackgroundColor(0xCC141414);
        outer.setPadding(28, 16, 28, 16);
        /* Consume touches so slider drags / preset taps do not dismiss the HUD. */
        outer.setClickable(true);

        LinearLayout panel = new LinearLayout(context);
        panel.setOrientation(LinearLayout.HORIZONTAL);
        panel.setGravity(Gravity.CENTER_VERTICAL);

        LinearLayout sliders = new LinearLayout(context);
        sliders.setOrientation(LinearLayout.VERTICAL);

        tvBrightnessVal = new TextView(context);
        int initBrightProgress = (initialBrightnessPct < 0)
                ? 45
                : (initialBrightnessPct - BRIGHTNESS_MIN);
        sliders.addView(buildSliderRow(
                "Brightness",
                BRIGHTNESS_MAX - BRIGHTNESS_MIN,
                initBrightProgress,
                tvBrightnessVal,
                new SeekBar.OnSeekBarChangeListener() {
                    @Override
                    public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                        if (!fromUser) return;
                        int pct = progress + BRIGHTNESS_MIN;
                        updateBrightnessLabel(pct);
                        listener.onBrightnessChanged(pct);
                    }

                    @Override
                    public void onStartTrackingTouch(SeekBar bar) { }

                    @Override
                    public void onStopTrackingTouch(SeekBar bar) {
                        listener.onBrightnessCommitted();
                    }
                }));
        updateBrightnessLabel(initialBrightnessPct);

        tvContrastVal = new TextView(context);
        int initContrastProgress = initialContrastPct - CONTRAST_MIN;
        sliders.addView(buildSliderRow(
                "Contrast",
                CONTRAST_MAX - CONTRAST_MIN,
                initContrastProgress,
                tvContrastVal,
                new SeekBar.OnSeekBarChangeListener() {
                    @Override
                    public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                        if (!fromUser) return;
                        int pct = progress + CONTRAST_MIN;
                        updateContrastLabel(pct);
                        listener.onContrastChanged(pct);
                    }

                    @Override
                    public void onStartTrackingTouch(SeekBar bar) { }

                    @Override
                    public void onStopTrackingTouch(SeekBar bar) {
                        listener.onContrastCommitted();
                    }
                }));
        updateContrastLabel(initialContrastPct);

        panel.addView(sliders);

        Button btnReset = new Button(context);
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
        btnReset.setOnClickListener(v -> listener.onControlsReset());
        panel.addView(btnReset);

        outer.addView(panel);
        outer.addView(buildResolutionRow());
        return outer;
    }
}
