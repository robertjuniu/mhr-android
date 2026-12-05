package org.nx2a.rise;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.Insets;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.RadialGradient;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.os.Build;
import android.os.Bundle;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.animation.DecelerateInterpolator;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.TextView;
import java.io.File;
import java.util.Arrays;

/** On-screen touch controls modeled on the proven MHGU multitouch engine (floating sticks, 8% deadzone,
 *  per-stick sensitivity, continuous D-pad deformation, PressDepth pixel-only animation, Eden geometry,
 *  Switch/Xbox layouts, 3 profiles, live drag & tap-to-resize editor with Rise top bar) styled in
 *  Monster Hunter Rise's Kamura obsidian-lacquer and forged-gold aesthetic. No on-screen menu button:
 *  the in-game menu opens via Android Back / controller Menu button. */
final class TouchOverlay extends FrameLayout {
    static final String PREFS_NAME = "nx2a_touch";

    // Monster Hunter Rise (Kamura / Sunbreak) palette
    private static final int LACQUER_TOP = 0xDE1B212E;
    private static final int LACQUER_BOT = 0xE80A0D14;
    private static final int PRESSED_TOP = 0xEC4D3A1A;
    private static final int PRESSED_BOT = 0xEC241A0A;
    private static final int GOLD_EDGE   = 0xFFA48B56;
    private static final int GOLD_ACTIVE = 0xFFF7DC82;
    private static final int GOLD_INNER  = 0x6ED4BA7A;
    private static final int TEXT_IDLE   = 0xFFF2E6CA;
    private static final int TEXT_ACTIVE = 0xFFFFF7DE;
    private static final int GOLD        = 0xFFD9B864;
    private static final int GOLD_DIM    = 0xFF8C7647;
    private static final int INK         = 0xFFF1E6CB;
    private static final int MUTED       = 0xFFA79E8A;
    private static final int RED         = 0xFFD84040;

    interface Sink {
        void onTouchInput(long buttons, int lx, int ly, int rx, int ry);
    }

    interface ScreenSink {
        void onTouchScreen(int[] ids, float[] xs, float[] ys, int count);
    }

    interface OpacitySync {
        void onOpacityConfirmed(int pct);
    }

    private final SharedPreferences prefs;
    private final Sink sink;
    private final ScreenSink screenSink;
    private OpacitySync opacitySync;
    private final int[] stIds = new int[16];
    private final float[] stXs = new float[16], stYs = new float[16];
    private final Typeface font;
    private final Bitmap commonAtlas;
    private String prefix, layout;
    // 0..11 digital, 12 D-pad, 13..15 unused, 16 L-stick, 17 R-stick (no on-screen menu button)
    private final View[] controls = new View[18];
    private static final float[][] DEFAULT_POS = {
        {.755f, .71f}, {.707f, .825f}, {.707f, .595f}, {.659f, .71f}, {.82f, .345f}, {.91f, .345f},
        {.10f, .205f}, {.90f, .205f}, {.10f, .08f}, {.90f, .08f}, {.55f, .89f}, {.47f, .89f},
        {.27f, .74f}, {0, 0}, {0, 0}, {0, 0}, {.11f, .62f}, {.89f, .62f}
    };
    private final float[][] positions = new float[18][2];
    private static final String[] LABELS = {"A", "B", "X", "Y", "L3", "R3", "L", "R", "ZL", "ZR", "+", "−"};
    private final float[] individualScale = new float[18];
    private final Rect safe = new Rect();
    private Insets insets = Insets.NONE;
    private long buttons;
    private final int[] axes = new int[4];
    private boolean editing;
    private boolean rumble = true;
    private boolean xbox;
    private float scale;
    private float opacity;

    // Live editor state + snapshot for Cancel
    private int selectedId = -1;
    private boolean isDraggingControl;
    private final float[][] snapPos = new float[18][2];
    private final float[] snapIndScale = new float[18];
    private float snapScale = 1f, snapOpacity = 0.6f;
    private Runnable onEditExit;
    private final EditTopBar editBar;
    private final Paint focusPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path focusPath = new Path();

    TouchOverlay(Context context) {
        this(context, context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE),
             LauncherActivity::nativeTouch, LauncherActivity::nativeTouchScreen);
    }

    TouchOverlay(Context context, SharedPreferences prefs, Sink sink, ScreenSink screenSink) {
        super(context);
        this.prefs = prefs;
        this.sink = sink;
        this.screenSink = screenSink;
        this.font = loadRiseFont(context);
        this.commonAtlas = loadCommonAtlas(context);
        setMotionEventSplittingEnabled(true);
        setWillNotDraw(false);

        for (int i = 0; i < 18; i++) {
            if (i >= 13 && i <= 15) continue;
            if (i == 12) controls[i] = new Dpad(context);
            else if (i == 16 || i == 17) controls[i] = new Analog(context, i);
            else controls[i] = new Digital(context, i);
            controls[i].setFocusable(false);
            addView(controls[i]);
        }
        controls[12].bringToFront(); // A floating stick must not steal a new finger on the D-pad.

        editBar = new EditTopBar(context);
        editBar.setVisibility(GONE);
        addView(editBar);

        reloadConfig();

        // Transient system bars overlay the game; only the physical cutout changes its safe layout.
        if (Build.VERSION.SDK_INT >= 30) {
            setOnApplyWindowInsetsListener((v, value) -> {
                insets = value.getInsets(WindowInsets.Type.displayCutout());
                place();
                return value;
            });
        }
    }

    static Typeface loadRiseFont(Context ctx) {
        try {
            File f = new File(ctx.getFilesDir(), "launcher/title.otf");
            if (f.isFile()) return Typeface.createFromFile(f);
        } catch (RuntimeException ignored) { }
        return Typeface.create(Typeface.SERIF, Typeface.BOLD);
    }

    private static Bitmap loadCommonAtlas(Context ctx) {
        try {
            File f = new File(ctx.getFilesDir(), "launcher/common.png");
            if (f.isFile()) return BitmapFactory.decodeFile(f.getPath());
        } catch (RuntimeException ignored) { }
        return null;
    }

    void setOpacitySync(OpacitySync sync) { this.opacitySync = sync; }

    void setRumbleEnabled(boolean on) { this.rumble = on; }

    /** Reload profile, Xbox swap, global/individual scales, opacity, positions and stick sensitivities live. */
    void reloadConfig() {
        int prof = prefs.getInt("touchProfile", 0);
        prefix = "touch." + prof + ".";
        layout = prefix + "eden.";
        scale = Math.max(.7f, Math.min(1.5f, prefs.getInt(prefix + "size", 100) / 100f));
        opacity = Math.max(.2f, Math.min(.9f, prefs.getInt(prefix + "opacity", 60) / 100f));
        xbox = prefs.getBoolean("xbox", false);

        for (int i = 0; i < 18; i++) {
            positions[i][0] = DEFAULT_POS[i][0];
            positions[i][1] = DEFAULT_POS[i][1];
            if (controls[i] == null) continue;
            individualScale[i] = Math.max(.5f, Math.min(2f, prefs.getInt(prefix + "size." + i, 100) / 100f));
            positions[i][0] = coordinate(layout + i + ".x", DEFAULT_POS[i][0]);
            positions[i][1] = coordinate(layout + i + ".y", DEFAULT_POS[i][1]);
            controls[i].setAlpha(controlOpacity(controls[i].isPressed()));
            if (controls[i] instanceof Analog) ((Analog) controls[i]).reloadSensitivity();
        }
        if (xbox) { swap(0, 1); swap(2, 3); }
        place();
        invalidate();
    }

    void setOpacityPct(int pct) {
        float next = Math.max(.2f, Math.min(.9f, pct / 100f));
        if (Math.abs(next - opacity) < 0.005f) return;
        opacity = next;
        prefs.edit().putInt(prefix + "opacity", Math.max(20, Math.min(90, pct))).apply();
        for (View v : controls) if (v != null) v.setAlpha(controlOpacity(v.isPressed()));
        if (editing) editBar.invalidate();
    }

    void setGlobalScalePct(int pct) {
        float next = Math.max(.7f, Math.min(1.5f, pct / 100f));
        scale = next;
        prefs.edit().putInt(prefix + "size", Math.max(70, Math.min(150, pct))).apply();
        place();
        if (editing) editBar.invalidate();
    }

    void enterLiveEdit(Runnable onExit) {
        this.onEditExit = onExit;
        if (this.editing) return;
        // Snapshot current live state so Cancel restores 100% faithfully
        for (int i = 0; i < 18; i++) {
            snapPos[i][0] = positions[i][0];
            snapPos[i][1] = positions[i][1];
            snapIndScale[i] = individualScale[i];
        }
        snapScale = scale;
        snapOpacity = opacity;
        selectedId = -1;
        isDraggingControl = false;
        this.editing = true;
        clear();
        editBar.setVisibility(VISIBLE);
        editBar.setAlpha(1f);
        editBar.bringToFront();
        for (View v : controls) if (v != null) v.setAlpha(controlOpacity(false));
        place();
        editBar.invalidate();
        invalidate();
    }

    void confirmLiveEdit() {
        if (!editing) return;
        editing = false;
        selectedId = -1;
        isDraggingControl = false;
        editBar.setVisibility(GONE);
        clear();
        savePositions();
        SharedPreferences.Editor ed = prefs.edit();
        int opPct = Math.max(20, Math.min(90, Math.round(opacity * 100f)));
        int scPct = Math.max(70, Math.min(150, Math.round(scale * 100f)));
        ed.putInt(prefix + "opacity", opPct);
        ed.putInt(prefix + "size", scPct);
        for (int i = 0; i < 18; i++) {
            if (controls[i] != null) {
                ed.putInt(prefix + "size." + i, Math.max(50, Math.min(200, Math.round(individualScale[i] * 100f))));
            }
        }
        ed.putBoolean("touchEdit", false).apply();
        if (opacitySync != null) opacitySync.onOpacityConfirmed(opPct);
        for (View v : controls) if (v != null) v.setAlpha(controlOpacity(false));
        invalidate();
        Runnable cb = onEditExit; onEditExit = null;
        if (cb != null) cb.run();
    }

    void cancelLiveEdit() {
        if (!editing) return;
        editing = false;
        selectedId = -1;
        isDraggingControl = false;
        editBar.setVisibility(GONE);
        for (int i = 0; i < 18; i++) {
            positions[i][0] = snapPos[i][0];
            positions[i][1] = snapPos[i][1];
            individualScale[i] = snapIndScale[i];
        }
        scale = snapScale;
        opacity = snapOpacity;
        clear();
        for (View v : controls) if (v != null) v.setAlpha(controlOpacity(false));
        place();
        invalidate();
        Runnable cb = onEditExit; onEditExit = null;
        if (cb != null) cb.run();
    }

    private void resetLiveEditToDefaults() {
        scale = 1.0f;
        opacity = 0.60f;
        for (int i = 0; i < 18; i++) {
            positions[i][0] = DEFAULT_POS[i][0];
            positions[i][1] = DEFAULT_POS[i][1];
            individualScale[i] = 1.0f;
        }
        if (xbox) { swap(0, 1); swap(2, 3); }
        selectedId = -1;
        for (View v : controls) if (v != null) v.setAlpha(controlOpacity(false));
        place();
        editBar.invalidate();
        invalidate();
    }

    boolean isEditing() { return editing; }

    private String controlName(int id) {
        if (id < 0) return Tr.s("Todos os controles", "All controls");
        if (id < 12) return Tr.s("Botão ", "Button ") + LABELS[id];
        if (id == 12) return Tr.s("Direcional (D-pad)", "D-pad");
        if (id == 16) return Tr.s("Analógico esq.", "Left stick");
        if (id == 17) return Tr.s("Analógico dir.", "Right stick");
        return Tr.s("Controle", "Control");
    }

    static void resetCurrentProfile(SharedPreferences prefs) {
        String prefix = "touch." + prefs.getInt("touchProfile", 0) + ".";
        SharedPreferences.Editor edit = prefs.edit();
        for (String key : prefs.getAll().keySet()) {
            if (key.startsWith(prefix + "eden.") || key.startsWith(prefix + "size.")) edit.remove(key);
        }
        edit.remove(prefix + "size").remove(prefix + "opacity").apply();
    }

    /** Used only from the pre-game launcher Settings tab (before the game runs). */
    static void showSizes(Activity activity, SharedPreferences prefs, Runnable onChange) {
        int[] ids = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 16, 17};
        String[] names = Arrays.copyOf(LABELS, 15);
        names[12] = Tr.s("Direcional (D-pad)", "D-pad");
        names[13] = Tr.s("Analógico esquerdo", "Left stick");
        names[14] = Tr.s("Analógico direito", "Right stick");
        new AlertDialog.Builder(activity, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(Tr.s("Tamanho por botão", "Per-button size"))
            .setItems(names, (dialog, index) -> {
                String key = "touch." + prefs.getInt("touchProfile", 0) + ".size." + ids[index];
                LinearLayout box = new LinearLayout(activity);
                box.setOrientation(LinearLayout.VERTICAL);
                int pad = Math.round(18 * activity.getResources().getDisplayMetrics().density);
                box.setPadding(pad, pad, pad, pad);
                TextView value = new TextView(activity);
                value.setTextColor(TEXT_IDLE);
                value.setTextSize(17);
                SeekBar bar = new SeekBar(activity);
                bar.setMax(150); // 50..200 mapped as progress + 50
                int cur = Math.max(50, Math.min(200, prefs.getInt(key, 100)));
                bar.setProgress(cur - 50);
                value.setText(names[index] + ": " + cur + "%");
                box.addView(value);
                box.addView(bar, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, pad * 3));
                bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
                    @Override public void onProgressChanged(SeekBar b, int p, boolean user) {
                        if (user) {
                            int v = p + 50;
                            prefs.edit().putInt(key, v).apply();
                            value.setText(names[index] + ": " + v + "%");
                            if (onChange != null) onChange.run();
                        }
                    }
                    @Override public void onStartTrackingTouch(SeekBar b) { }
                    @Override public void onStopTrackingTouch(SeekBar b) { }
                });
                new AlertDialog.Builder(activity, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                    .setTitle(names[index])
                    .setView(box)
                    .setPositiveButton(Tr.s("Fechar", "Close"), null)
                    .setNeutralButton(Tr.s("Padrão", "Default"), (d, which) -> {
                        prefs.edit().putInt(key, 100).apply();
                        if (onChange != null) onChange.run();
                    })
                    .show();
            })
            .setNegativeButton(Tr.s("Cancelar", "Cancel"), null)
            .show();
    }

    private float coordinate(String key, float fallback) {
        float n = prefs.getFloat(key, fallback);
        return Float.isFinite(n) ? Math.max(0, Math.min(1, n)) : fallback;
    }

    private int dp(float n) { return Math.round(n * getResources().getDisplayMetrics().density); }
    private float dpf(float n) { return n * getResources().getDisplayMetrics().density; }

    private void swap(int a, int b) { float[] p = positions[a]; positions[a] = positions[b]; positions[b] = p; }

    @Override protected void onMeasure(int w, int h) {
        place(MeasureSpec.getSize(w), MeasureSpec.getSize(h));
        super.onMeasure(w, h);
    }

    private void place() { place(getWidth(), getHeight()); }

    private void place(int w, int h) {
        if (w == 0 || h == 0) return;
        safe.set(insets.left + dp(6), insets.top + dp(6), w - insets.right - dp(6), h - insets.bottom - dp(6));
        float unit = Math.min(safe.height(), safe.width() / 1.78f);
        for (int i = 0; i < 18; i++) {
            if (controls[i] == null) continue;
            boolean shoulder = i >= 6 && i <= 9, large = i == 12 || i >= 16;
            int width = Math.round(unit * (large ? .29f : shoulder ? .26f : i >= 10 ? .065f : .125f) * scale * individualScale[i]);
            int height = Math.round(unit * (large ? .29f : shoulder ? .09f : i >= 10 ? .065f : .125f) * scale * individualScale[i]);
            width = Math.min(safe.width(), Math.max(dp(48), width));
            height = Math.min(safe.height(), Math.max(dp(48), height));
            LayoutParams p = new LayoutParams(width, height);
            p.leftMargin = Math.round(Math.max(safe.left, Math.min(safe.right - width, safe.left + positions[i][0] * safe.width() - width / 2f)));
            p.topMargin = Math.round(Math.max(safe.top, Math.min(safe.bottom - height, safe.top + positions[i][1] * safe.height() - height / 2f)));
            LayoutParams old = (LayoutParams) controls[i].getLayoutParams();
            if (old.width != p.width || old.height != p.height || old.leftMargin != p.leftMargin || old.topMargin != p.topMargin)
                controls[i].setLayoutParams(p);
        }
        int barW = Math.min(Math.max(dp(310), Math.round(safe.width() * 0.54f)), dp(420));
        int barH = dp(82);
        LayoutParams bp = new LayoutParams(barW, barH);
        bp.gravity = Gravity.TOP | Gravity.START;
        bp.leftMargin = Math.round(safe.centerX() - barW / 2f);
        bp.topMargin = insets.top + dp(8);
        LayoutParams old = (LayoutParams) editBar.getLayoutParams();
        if (old.width != bp.width || old.height != bp.height || old.gravity != bp.gravity || old.leftMargin != bp.leftMargin || old.topMargin != bp.topMargin)
            editBar.setLayoutParams(bp);
    }

    @Override protected void onDraw(Canvas c) {
        if (editing) {
            // Subtle darkened scrim so the live game dims softly and the controls stand out in focus
            c.drawColor(0x8C07090F);
        }
    }

    @Override protected void dispatchDraw(Canvas c) {
        super.dispatchDraw(c);
        if (editing && selectedId >= 0 && selectedId < 18 && controls[selectedId] != null) {
            View v = controls[selectedId];
            float pad = dpf(4f);
            float l = v.getLeft() - pad, t = v.getTop() - pad, r = v.getRight() + pad, b = v.getBottom() + pad;
            // Subtle warm gold highlight frame
            focusPaint.setStyle(Paint.Style.STROKE);
            focusPaint.setStrokeWidth(dpf(1.2f));
            focusPaint.setColor(0x99F7DC82);
            c.drawRect(l, t, r, b, focusPaint);
            // Rise crimson selection corner brackets (same signature look as LauncherView)
            focusPaint.setStrokeWidth(dpf(2.4f));
            focusPaint.setColor(RED);
            float k = Math.min(dpf(11f), Math.min(r - l, b - t) * 0.28f);
            focusPath.reset();
            focusPath.moveTo(l, t + k); focusPath.lineTo(l, t); focusPath.lineTo(l + k, t);
            focusPath.moveTo(r - k, t); focusPath.lineTo(r, t); focusPath.lineTo(r, t + k);
            focusPath.moveTo(r, b - k); focusPath.lineTo(r, b); focusPath.lineTo(r - k, b);
            focusPath.moveTo(l + k, b); focusPath.lineTo(l, b); focusPath.lineTo(l, b - k);
            c.drawPath(focusPath, focusPaint);
        }
    }

    private float dragStartX, dragStartY, dragX, dragY;
    private boolean dragMoved;
    private boolean drag(int id, MotionEvent e) {
        View v = controls[id];
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            dragStartX = dragX = e.getRawX();
            dragStartY = dragY = e.getRawY();
            dragMoved = false;
            positions[id][0] = (v.getLeft() + v.getWidth() / 2f - safe.left) / safe.width();
            positions[id][1] = (v.getTop() + v.getHeight() / 2f - safe.top) / safe.height();
            invalidate();
        }
        if (action == MotionEvent.ACTION_MOVE && safe.width() > 0 && safe.height() > 0) {
            float slop = dpf(8f);
            if (!dragMoved && Math.hypot(e.getRawX() - dragStartX, e.getRawY() - dragStartY) >= slop) {
                dragMoved = true;
                isDraggingControl = true;
                selectedId = id;
                editBar.setAlpha(0.35f);
                editBar.invalidate();
            }
            if (dragMoved) {
                positions[id][0] = Math.max(0, Math.min(1, positions[id][0] + (e.getRawX() - dragX) / safe.width()));
                positions[id][1] = Math.max(0, Math.min(1, positions[id][1] + (e.getRawY() - dragY) / safe.height()));
                dragX = e.getRawX();
                dragY = e.getRawY();
                place();
                invalidate();
            }
        }
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            if (isDraggingControl) {
                isDraggingControl = false;
                editBar.setAlpha(1f);
            }
            if (action == MotionEvent.ACTION_UP && !dragMoved) {
                // Short tap (without holding/dragging): toggle selection to resize this button in the top bar
                selectedId = (selectedId == id) ? -1 : id;
                tickHaptic(v);
                editBar.invalidate();
                invalidate();
            }
        }
        return true;
    }

    private void savePositions() {
        SharedPreferences.Editor edit = prefs.edit();
        for (int i = 0; i < 18; i++) {
            if (controls[i] != null) {
                int source = xbox && i < 4 ? (i ^ 1) : i;
                edit.putFloat(layout + i + ".x", positions[source][0]);
                edit.putFloat(layout + i + ".y", positions[source][1]);
            }
        }
        edit.apply();
    }

    private void setButton(int bit, boolean held) {
        long next = held ? buttons | (1L << bit) : buttons & ~(1L << bit);
        if (next != buttons) {
            buttons = next;
            publish();
        }
    }

    private void publish() {
        if (sink != null) sink.onTouchInput(buttons, axes[0], axes[1], axes[2], axes[3]);
    }

    private float controlOpacity(boolean held) {
        return editing ? Math.max(.35f, opacity) : held ? Math.min(1, opacity + .20f) : Math.max(.2f, opacity * .8f);
    }

    private void feedback(View control, boolean held) {
        control.setAlpha(controlOpacity(held));
    }

    private void tickHaptic(View v) {
        if (rumble) v.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
    }

    void clear() {
        buttons = 0;
        Arrays.fill(axes, 0);
        publish();
        if (screenSink != null) screenSink.onTouchScreen(stIds, stXs, stYs, 0);
        for (View v : controls) {
            if (v == null) continue;
            v.setPressed(false);
            if (v instanceof Digital) v.removeCallbacks(((Digital) v).release);
            if (v instanceof Pad) ((Pad) v).reset();
        }
        for (View v : controls) {
            if (v instanceof Digital) ((Digital) v).depth.reset();
            else if (v instanceof Dpad) for (PressDepth tip : ((Dpad) v).tips) tip.reset();
        }
        for (View v : controls) if (v != null) v.setAlpha(controlOpacity(false));
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        if (editing) {
            // Tapping empty space in live edit mode deselects any button (returns Size slider to Global)
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN && selectedId >= 0) {
                selectedId = -1;
                editBar.invalidate();
                invalidate();
            }
            return true;
        }
        if (screenSink == null) return false;
        int w = getWidth(), h = getHeight();
        if (w <= 0 || h <= 0) return false;
        int act = e.getActionMasked(), ai = e.getActionIndex();
        int pc = e.getPointerCount(), n = 0;
        for (int i = 0; i < pc && n < 16; i++) {
            boolean lifted = act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL ||
                (act == MotionEvent.ACTION_POINTER_UP && i == ai);
            if (lifted) continue;
            stIds[n] = e.getPointerId(i);
            stXs[n] = e.getX(i) / (float) w;
            stYs[n] = e.getY(i) / (float) h;
            n++;
        }
        screenSink.onTouchScreen(stIds, stXs, stYs, n);
        return true;
    }

    @Override protected void onDetachedFromWindow() {
        clear();
        super.onDetachedFromWindow();
    }

    private static void drawDiamond(Canvas c, float cx, float cy, float r, Paint p) {
        Path d = new Path();
        d.moveTo(cx, cy - r);
        d.lineTo(cx + r, cy);
        d.lineTo(cx, cy + r);
        d.lineTo(cx - r, cy);
        d.close();
        c.drawPath(d, p);
    }

    /** Rise-styled top bar shown during live control editing:
     *  Top row: active target label (Global or tapped button) + Restaurar / Cancelar / Confirmar.
     *  Bottom row: live Opacity slider (20-90%) and live Size slider (global 70-150% or selected button 50-200%). */
    private final class EditTopBar extends View {
        private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        private final Paint tp = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF box = new RectF();
        private final RectF rReset = new RectF(), rCancel = new RectF(), rConfirm = new RectF();
        private final RectF trOpacity = new RectF(), trSize = new RectF();
        private final Rect srcHalf = new Rect(), srcBody = new Rect();
        private final RectF dstTmp = new RectF();
        private int downBtn = -1;     // 0=reset, 1=cancel, 2=confirm
        private int activeSlider = -1; // 0=opacity, 1=size

        EditTopBar(Context ctx) {
            super(ctx);
            tp.setTypeface(font);
            setFocusable(false);
        }

        private void drawPlate(Canvas c, RectF r, boolean sel) {
            if (commonAtlas == null) {
                p.setStyle(Paint.Style.FILL);
                p.setColor(sel ? 0xFF705731 : 0xFF282B33);
                c.drawRoundRect(r, dpf(3), dpf(3), p);
                p.setStyle(Paint.Style.STROKE);
                p.setStrokeWidth(dpf(1.1f));
                p.setColor(sel ? GOLD : GOLD_DIM);
                c.drawRoundRect(r, dpf(3), dpf(3), p);
                p.setStyle(Paint.Style.FILL);
                return;
            }
            int sx = sel ? 70 : 42, sy = 258;
            float k = r.height() / 39f, cw = Math.min(26 * k, r.width() / 2f);
            srcHalf.set(sx, sy, sx + 26, sy + 39);
            srcBody.set(sx + 23, sy, sx + 25, sy + 39);
            if (r.width() > 2 * cw) {
                dstTmp.set(r.left + cw - 1, r.top, r.right - cw + 1, r.bottom);
                c.drawBitmap(commonAtlas, srcBody, dstTmp, p);
            }
            dstTmp.set(r.left, r.top, r.left + cw, r.bottom);
            c.drawBitmap(commonAtlas, srcHalf, dstTmp, p);
            c.save();
            c.scale(-1, 1, r.right - cw / 2f, 0);
            dstTmp.set(r.right - cw, r.top, r.right, r.bottom);
            c.drawBitmap(commonAtlas, srcHalf, dstTmp, p);
            c.restore();
        }

        private void drawSlider(Canvas c, RectF hit, String label, int val, int min, int max) {
            float cy = hit.centerY();
            tp.setTextAlign(Paint.Align.LEFT);
            tp.setTextSize(dpf(10.5f));
            tp.setColor(MUTED);
            Paint.FontMetrics fm = tp.getFontMetrics();
            float base = cy - (fm.ascent + fm.descent) * 0.5f;
            c.drawText(label, hit.left, base, tp);

            String pct = val + "%";
            tp.setTextAlign(Paint.Align.RIGHT);
            tp.setColor(INK);
            c.drawText(pct, hit.right, base, tp);

            float lblW = tp.measureText(label) + dpf(7f);
            float valW = tp.measureText("200%") + dpf(5f);
            float tL = hit.left + lblW, tR = hit.right - valW;
            if (tR <= tL + dpf(20f)) return;
            float frac = Math.max(0f, Math.min(1f, (val - min) / (float) Math.max(1, max - min)));
            float kx = tL + frac * (tR - tL);

            p.setStyle(Paint.Style.FILL);
            p.setColor(0x90000000);
            c.drawRoundRect(tL, cy - dpf(2f), tR, cy + dpf(2f), dpf(2f), dpf(2f), p);
            p.setColor(GOLD);
            c.drawRoundRect(tL, cy - dpf(2f), kx, cy + dpf(2f), dpf(2f), dpf(2f), p);
            drawDiamond(c, kx, cy, dpf(6f), p);
        }

        private void applySlider(int which, float x) {
            RectF hit = which == 0 ? trOpacity : trSize;
            String label = which == 0 ? Tr.s("Opacidade", "Opacity") : Tr.s("Tamanho", "Size");
            tp.setTextSize(dpf(10.5f));
            float lblW = tp.measureText(label) + dpf(7f);
            float valW = tp.measureText("200%") + dpf(5f);
            float tL = hit.left + lblW, tR = hit.right - valW;
            if (tR <= tL + dpf(10f)) return;
            float frac = Math.max(0f, Math.min(1f, (x - tL) / (tR - tL)));
            if (which == 0) {
                int v = 20 + Math.round(frac * 70f / 5f) * 5;
                opacity = Math.max(.2f, Math.min(.9f, v / 100f));
                for (View ctl : controls) if (ctl != null) ctl.setAlpha(controlOpacity(false));
            } else if (selectedId >= 0 && selectedId < 18) {
                int v = 50 + Math.round(frac * 150f / 5f) * 5;
                individualScale[selectedId] = Math.max(.5f, Math.min(2f, v / 100f));
                place();
                TouchOverlay.this.invalidate();
            } else {
                int v = 70 + Math.round(frac * 80f / 5f) * 5;
                scale = Math.max(.7f, Math.min(1.5f, v / 100f));
                place();
                TouchOverlay.this.invalidate();
            }
            invalidate();
        }

        @Override protected void onDraw(Canvas c) {
            float w = getWidth(), h = getHeight();
            if (w <= 0 || h <= 0) return;

            // Kamura obsidian panel with subtle top gold sheen & double border
            box.set(dpf(1), dpf(1), w - dpf(1), h - dpf(1));
            p.setStyle(Paint.Style.FILL);
            p.setShader(null);
            p.setColor(0xEB0A0C11);
            c.drawRoundRect(box, dpf(5), dpf(5), p);
            p.setShader(new LinearGradient(0, box.top, 0, box.top + dpf(30), 0x26D9B864, 0x00D9B864, Shader.TileMode.CLAMP));
            c.drawRoundRect(box, dpf(5), dpf(5), p);
            p.setShader(null);

            p.setStyle(Paint.Style.STROKE);
            p.setStrokeWidth(dpf(1.25f));
            p.setColor(GOLD_DIM);
            c.drawRoundRect(box, dpf(5), dpf(5), p);
            box.inset(dpf(3), dpf(3));
            p.setStrokeWidth(dpf(0.65f));
            p.setColor(GOLD_INNER);
            c.drawRoundRect(box, dpf(3), dpf(3), p);
            p.setStyle(Paint.Style.FILL);

            // Row 1: target name on left + 3 action buttons on right
            float padX = dpf(10), topY = dpf(7), row1H = dpf(27);
            float btnH = dpf(25), gap = dpf(5);
            String sConfirm = Tr.s("Confirmar", "Confirm");
            String sCancel  = Tr.s("Cancelar", "Cancel");
            String sReset   = Tr.s("Padrão", "Reset");
            tp.setTextSize(dpf(10.8f));
            float wConfirm = Math.max(dpf(70), tp.measureText(sConfirm) + dpf(18));
            float wCancel  = Math.max(dpf(64), tp.measureText(sCancel) + dpf(18));
            float wReset   = Math.max(dpf(56), tp.measureText(sReset) + dpf(16));

            float rx = w - padX;
            rConfirm.set(rx - wConfirm, topY, rx, topY + btnH); rx -= wConfirm + gap;
            rCancel.set(rx - wCancel, topY, rx, topY + btnH);   rx -= wCancel + gap;
            rReset.set(rx - wReset, topY, rx, topY + btnH);

            // Target diamond + label
            float cy1 = topY + row1H * 0.5f;
            p.setColor(selectedId >= 0 ? RED : GOLD);
            drawDiamond(c, padX + dpf(4), cy1, dpf(3.2f), p);
            tp.setTextAlign(Paint.Align.LEFT);
            tp.setTextSize(dpf(11.4f));
            tp.setColor(selectedId >= 0 ? GOLD_ACTIVE : INK);
            Paint.FontMetrics fm1 = tp.getFontMetrics();
            float base1 = cy1 - (fm1.ascent + fm1.descent) * 0.5f;
            String title = controlName(selectedId);
            float maxTitleW = Math.max(dpf(40), rReset.left - (padX + dpf(16)));
            while (title.length() > 4 && tp.measureText(title) > maxTitleW) title = title.substring(0, title.length() - 2) + "…";
            c.drawText(title, padX + dpf(11), base1, tp);

            // Action plates
            drawPlate(c, rReset, downBtn == 0);
            drawPlate(c, rCancel, downBtn == 1);
            drawPlate(c, rConfirm, true);

            tp.setTextAlign(Paint.Align.CENTER);
            tp.setTextSize(dpf(10.8f));
            Paint.FontMetrics fmB = tp.getFontMetrics();
            float bOff = -(fmB.ascent + fmB.descent) * 0.5f;
            tp.setColor(MUTED);
            c.drawText(sReset, rReset.centerX(), rReset.centerY() + bOff, tp);
            tp.setColor(INK);
            c.drawText(sCancel, rCancel.centerX(), rCancel.centerY() + bOff, tp);
            tp.setColor(0xFFFFF3D4);
            c.drawText(sConfirm, rConfirm.centerX(), rConfirm.centerY() + bOff, tp);

            // Subtle gold divider between rows
            float divY = topY + row1H + dpf(5);
            p.setShader(new LinearGradient(padX, 0, w - padX, 0, new int[]{0x00D9B864, 0x90D9B864, 0x00D9B864}, null, Shader.TileMode.CLAMP));
            p.setStrokeWidth(dpf(0.85f));
            c.drawLine(padX, divY, w - padX, divY, p);
            p.setShader(null);

            // Row 2: Opacity slider (left) + Size slider (right)
            float row2Top = divY + dpf(3), row2Bot = h - dpf(7);
            float midX = w * 0.5f, sGap = dpf(12);
            trOpacity.set(padX, row2Top, midX - sGap * 0.5f, row2Bot);
            trSize.set(midX + sGap * 0.5f, row2Top, w - padX, row2Bot);

            int opPct = Math.round(opacity * 100f);
            drawSlider(c, trOpacity, Tr.s("Opacidade", "Opacity"), opPct, 20, 90);
            if (selectedId >= 0 && selectedId < 18) {
                int szPct = Math.round(individualScale[selectedId] * 100f);
                drawSlider(c, trSize, Tr.s("Tamanho", "Size"), szPct, 50, 200);
            } else {
                int szPct = Math.round(scale * 100f);
                drawSlider(c, trSize, Tr.s("Tamanho", "Size"), szPct, 70, 150);
            }
        }

        @Override public boolean onTouchEvent(MotionEvent e) {
            float x = e.getX(), y = e.getY();
            switch (e.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
                    downBtn = -1; activeSlider = -1;
                    if (rReset.contains(x, y)) downBtn = 0;
                    else if (rCancel.contains(x, y)) downBtn = 1;
                    else if (rConfirm.contains(x, y)) downBtn = 2;
                    else if (trOpacity.contains(x, y)) { activeSlider = 0; applySlider(0, x); }
                    else if (trSize.contains(x, y)) { activeSlider = 1; applySlider(1, x); }
                    invalidate();
                    return true;
                case MotionEvent.ACTION_MOVE:
                    if (activeSlider >= 0) applySlider(activeSlider, x);
                    return true;
                case MotionEvent.ACTION_UP:
                    int d = downBtn; downBtn = -1;
                    if (activeSlider >= 0) { activeSlider = -1; tickHaptic(this); invalidate(); return true; }
                    invalidate();
                    if (d == 0 && rReset.contains(x, y)) { tickHaptic(this); resetLiveEditToDefaults(); }
                    else if (d == 1 && rCancel.contains(x, y)) { tickHaptic(this); cancelLiveEdit(); }
                    else if (d == 2 && rConfirm.contains(x, y)) { tickHaptic(this); confirmLiveEdit(); }
                    return true;
                case MotionEvent.ACTION_CANCEL:
                    downBtn = -1; activeSlider = -1; invalidate();
                    return true;
            }
            return true;
        }
    }

    private final class PressDepth {
        final View owner;
        float amount;
        boolean held;
        ValueAnimator animation;

        PressDepth(View owner) { this.owner = owner; }

        void set(boolean pressed) {
            if (held == pressed) return;
            held = pressed;
            if (animation != null) animation.cancel();
            if (!ValueAnimator.areAnimatorsEnabled()) { amount = pressed ? 1 : 0; owner.invalidate(); return; }
            animation = ValueAnimator.ofFloat(amount, pressed ? 1f : 0f);
            animation.setDuration(pressed ? 65 : 100);
            animation.setInterpolator(new DecelerateInterpolator());
            animation.addUpdateListener(a -> { amount = (Float) a.getAnimatedValue(); owner.invalidate(); });
            animation.addListener(new AnimatorListenerAdapter() {
                @Override public void onAnimationEnd(Animator a) { animation = null; }
            });
            animation.start();
        }

        void draw(Canvas canvas) {
            // Animate pixels only: moving/scaling the View would change finger capture.
            float s = 1 - .06f * amount;
            canvas.translate(0, dp(1.5f) * amount);
            canvas.scale(s, s, owner.getWidth() / 2f, owner.getHeight() / 2f);
        }

        void reset() {
            if (animation != null) animation.cancel();
            animation = null;
            held = false;
            amount = 0;
            owner.invalidate();
        }
    }

    /** Rise Kamura obsidian-lacquer & forged-gold button plate. */
    private final class Plate extends Drawable {
        final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        final RectF r = new RectF();
        final boolean shoulder, face;

        Plate(boolean shoulder, boolean face) { this.shoulder = shoulder; this.face = face; }

        @Override public void draw(Canvas c) {
            r.set(getBounds());
            r.inset(dp(3), shoulder ? Math.max(dp(4), r.height() * .14f) : dp(3));
            boolean pressed = isState(android.R.attr.state_pressed);
            float corner = shoulder ? dp(5) : r.width() / 2f;

            // Obsidian lacquer vertical fill (warm forged bronze-gold when pressed)
            p.setStyle(Paint.Style.FILL);
            p.setShader(new LinearGradient(0, r.top, 0, r.bottom,
                pressed ? PRESSED_TOP : LACQUER_TOP,
                pressed ? PRESSED_BOT : LACQUER_BOT, Shader.TileMode.CLAMP));
            c.drawRoundRect(r, corner, corner, p);
            p.setShader(null);

            // Outer forged-gold rim
            p.setStyle(Paint.Style.STROKE);
            p.setStrokeWidth(dp(pressed ? 1.5f : 1.15f));
            p.setColor(pressed ? GOLD_ACTIVE : GOLD_EDGE);
            c.drawRoundRect(r, corner, corner, p);

            // Engraved inner hairline
            r.inset(dp(3), dp(3));
            p.setStrokeWidth(dp(.65f));
            p.setColor(pressed ? 0xAAF7DC82 : GOLD_INNER);
            c.drawRoundRect(r, Math.max(dp(2), corner - dp(2.5f)), Math.max(dp(2), corner - dp(2.5f)), p);

            // Subtle Kamura gold diamond accents
            p.setStyle(Paint.Style.FILL);
            p.setColor(pressed ? GOLD_ACTIVE : GOLD_EDGE);
            float dm = dp(2.2f);
            if (shoulder && r.width() > dp(36)) {
                drawDiamond(c, r.left + dp(6), r.centerY(), dm, p);
                drawDiamond(c, r.right - dp(6), r.centerY(), dm, p);
            } else if (face && r.width() > dp(30)) {
                drawDiamond(c, r.centerX(), r.top + dp(1.2f), dp(1.8f), p);
                drawDiamond(c, r.centerX(), r.bottom - dp(1.2f), dp(1.8f), p);
            }
        }

        private boolean isState(int state) { for (int n : getState()) if (n == state) return true; return false; }
        @Override public boolean isStateful() { return true; }
        @Override protected boolean onStateChange(int[] states) { invalidateSelf(); return true; }
        @Override public void setAlpha(int alpha) { }
        @Override public void setColorFilter(ColorFilter filter) { }
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }

    private final class Digital extends Button {
        final PressDepth depth = new PressDepth(this);
        final int bit;
        boolean fromTouch;
        final Runnable release;

        Digital(Context c, int bit) {
            super(c);
            this.bit = bit;
            this.release = () -> { setButton(bit, false); setPressed(false); };
            setText(LABELS[bit]);
            setTextColor(TEXT_IDLE);
            setTextSize(bit >= 10 ? 17 : bit >= 6 ? 15 : 16);
            setTypeface(font);
            setShadowLayer(dp(2), 0, dp(1), 0xCC000000);
            setContentDescription("Botão " + LABELS[bit]);
            setPadding(0, 0, 0, 0);
            setMinWidth(0);
            setMinHeight(0);
            setAllCaps(false);
            setStateListAnimator(null);
            setBackground(new Plate(bit >= 6 && bit <= 9, bit < 4));
        }

        @Override public void setPressed(boolean pressed) {
            boolean changed = isPressed() != pressed;
            super.setPressed(pressed);
            setTextColor(pressed ? TEXT_ACTIVE : TEXT_IDLE);
            if (depth != null) depth.set(pressed);
            if (changed) feedback(this, pressed);
        }

        @Override public void draw(Canvas canvas) {
            int save = canvas.save();
            depth.draw(canvas);
            super.draw(canvas);
            canvas.restoreToCount(save);
        }

        @Override public boolean onTouchEvent(MotionEvent e) {
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN && getParent() != null)
                getParent().requestDisallowInterceptTouchEvent(true);
            if (editing) return drag(bit, e);
            removeCallbacks(release);
            int action = e.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN) tickHaptic(this);
            // A game command belongs to the captured fingers, not the button's current hit rectangle.
            boolean held = action != MotionEvent.ACTION_UP && action != MotionEvent.ACTION_CANCEL &&
                e.getPointerCount() > (action == MotionEvent.ACTION_POINTER_UP ? 1 : 0);
            setButton(bit, held);
            setPressed(held);
            if (action == MotionEvent.ACTION_UP) { fromTouch = true; performClick(); fromTouch = false; }
            return true;
        }

        @Override public boolean performClick() {
            boolean result = super.performClick();
            if (!fromTouch && !editing) {
                setButton(bit, true);
                setPressed(true);
                removeCallbacks(release);
                postDelayed(release, 120);
            }
            return result;
        }
    }

    private abstract class Pad extends View {
        final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        final int id;
        int pointer = -1;
        float x, y;
        final Runnable release = () -> { update(0, 0); reset(); };

        Pad(Context c, int id) { super(c); this.id = id; setClickable(true); }

        @Override public void setPressed(boolean pressed) {
            boolean changed = isPressed() != pressed;
            super.setPressed(pressed);
            if (changed) feedback(this, pressed);
        }

        void reset() { removeCallbacks(release); pointer = -1; x = y = 0; setPressed(false); invalidate(); }

        abstract void update(float dx, float dy);

        @Override public boolean onTouchEvent(MotionEvent e) {
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN && !editing) {
                float dx = e.getX() - getWidth() / 2f, dy = e.getY() - getHeight() / 2f;
                float radius = Math.min(getWidth(), getHeight()) / 2f;
                if (id >= 16 && dx * dx + dy * dy > radius * radius) return false;
                float arm = Math.min(getWidth(), getHeight()) * .16f + dp(6);
                if (id == 12 && Math.abs(dx) > arm && Math.abs(dy) > arm) return false;
            }
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN && getParent() != null)
                getParent().requestDisallowInterceptTouchEvent(true);
            if (editing) return drag(id, e);
            int action = e.getActionMasked();
            removeCallbacks(release);
            if (action == MotionEvent.ACTION_DOWN) {
                pointer = e.getPointerId(0);
                tickHaptic(this);
                if (id >= 16) {
                    // Float the base under the initial touch; only later movement sends an axis.
                    setTranslationX(e.getX() - getWidth() / 2f);
                    setTranslationY(e.getY() - getHeight() / 2f);
                    update(0, 0);
                    return true;
                }
            }
            if (action == MotionEvent.ACTION_CANCEL || action == MotionEvent.ACTION_UP ||
                (action == MotionEvent.ACTION_POINTER_UP && e.getPointerId(e.getActionIndex()) == pointer)) {
                update(0, 0);
                reset();
                if (action == MotionEvent.ACTION_UP) performClick();
                return true;
            }
            int at = e.findPointerIndex(pointer);
            if (at >= 0) update((e.getX(at) - getWidth() / 2f) / (getWidth() * .4f), (e.getY(at) - getHeight() / 2f) / (getHeight() * .4f));
            return true;
        }

        @Override public boolean performClick() { super.performClick(); return true; }

        @Override public void onInitializeAccessibilityNodeInfo(AccessibilityNodeInfo info) {
            super.onInitializeAccessibilityNodeInfo(info);
            info.addAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_SCROLL_UP);
            info.addAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_SCROLL_DOWN);
            info.addAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_SCROLL_LEFT);
            info.addAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_SCROLL_RIGHT);
        }

        @Override public boolean performAccessibilityAction(int action, Bundle args) {
            if (action == android.R.id.accessibilityActionScrollUp) update(0, -1);
            else if (action == android.R.id.accessibilityActionScrollDown) update(0, 1);
            else if (action == android.R.id.accessibilityActionScrollLeft) update(-1, 0);
            else if (action == android.R.id.accessibilityActionScrollRight) update(1, 0);
            else return super.performAccessibilityAction(action, args);
            removeCallbacks(release);
            postDelayed(release, 150);
            return true;
        }
    }

    private final class Analog extends Pad {
        float sensitivity = 1f;

        Analog(Context c, int id) {
            super(c, id);
            setContentDescription(id == 16 ? Tr.s("Analógico de movimentação", "Movement stick") : Tr.s("Analógico da câmera", "Camera stick"));
        }

        void reloadSensitivity() {
            this.sensitivity = Math.max(.25f, Math.min(2f, prefs.getInt(prefix + (id == 16 ? "moveSensitivity" : "cameraSensitivity"), 100) / 100f));
        }

        @Override void reset() { setTranslationX(0); setTranslationY(0); super.reset(); }

        @Override void update(float dx, float dy) {
            float length = (float) Math.hypot(dx, dy), visual = Math.min(1, length);
            x = length > 0 ? dx / length * visual : 0;
            y = length > 0 ? dy / length * visual : 0;
            float amount = Math.min(1, Math.max(0, (length - .08f) / .92f) * sensitivity);
            int offset = id == 16 ? 0 : 2;
            axes[offset] = length > 0 ? Math.round(dx / length * amount * 32767) : 0;
            axes[offset + 1] = length > 0 ? Math.round(-dy / length * amount * 32767) : 0;
            publish();
            setPressed(amount > 0);
            invalidate();
        }

        @Override protected void onDraw(Canvas c) {
            float center = getWidth() / 2f, r = Math.min(getWidth(), getHeight()) / 2f - dp(4);
            boolean active = isPressed();

            // Outer obsidian gate
            paint.setStyle(Paint.Style.FILL);
            paint.setShader(new RadialGradient(center, center, r, 0xCC141923, 0xE2080A10, Shader.TileMode.CLAMP));
            c.drawCircle(center, center, r, paint);
            paint.setShader(null);

            // Outer forged-gold ring & engraved inner guide ring
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(dp(1.25f));
            paint.setColor(active ? GOLD_ACTIVE : GOLD_EDGE);
            c.drawCircle(center, center, r, paint);
            paint.setStrokeWidth(dp(.7f));
            paint.setColor(GOLD_INNER);
            c.drawCircle(center, center, r * .80f, paint);

            // 4 cardinal Kamura diamonds on the outer ring
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(active ? GOLD_ACTIVE : GOLD_EDGE);
            float dr = r * .90f, dm = dp(2.3f);
            drawDiamond(c, center, center - dr, dm, paint);
            drawDiamond(c, center, center + dr, dm, paint);
            drawDiamond(c, center - dr, center, dm, paint);
            drawDiamond(c, center + dr, center, dm, paint);

            // Floating thumb cap
            float cx = center + x * r * .52f, cy = center + y * r * .52f, kr = r * .38f;
            paint.setStyle(Paint.Style.FILL);
            paint.setShader(new RadialGradient(cx - kr * .2f, cy - kr * .25f, kr * 1.2f,
                active ? 0xF05E4720 : 0xE02D3342, active ? 0xF0251A0A : 0xE60F131B, Shader.TileMode.CLAMP));
            c.drawCircle(cx, cy, kr, paint);
            paint.setShader(null);

            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(dp(active ? 1.6f : 1.15f));
            paint.setColor(active ? GOLD_ACTIVE : TEXT_IDLE);
            c.drawCircle(cx, cy, kr, paint);

            paint.setStrokeWidth(dp(.7f));
            paint.setColor(active ? 0x99F7DC82 : GOLD_INNER);
            c.drawCircle(cx, cy, kr * .72f, paint);

            // Tiny center gold diamond emblem on thumb cap
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(active ? GOLD_ACTIVE : GOLD_EDGE);
            drawDiamond(c, cx, cy, dp(3.2f), paint);
        }
    }

    private final class Dpad extends Pad {
        final PressDepth[] tips = new PressDepth[4];
        final Path cross = new Path(), arrow = new Path();
        private float pressure;

        Dpad(Context c) {
            super(c, 12);
            for (int i = 0; i < 4; i++) tips[i] = new PressDepth(this);
            setContentDescription(Tr.s("Direcional digital", "D-pad"));
        }

        @Override void reset() { super.reset(); for (PressDepth tip : tips) tip.set(false); }

        private void point(Path path, float px, float py, boolean first) {
            float center = getWidth() / 2f, nx = (px - center) / center, ny = (py - center) / center;
            float bend = tips[nx < 0 ? 3 : 1].amount * nx * nx + tips[ny < 0 ? 0 : 2].amount * ny * ny;
            // One continuous deformation keeps the cross connected without arm-sized clips.
            float s = 1 - .02f * pressure - .04f * bend;
            float dx = center + (px - center) * s, dy = center + (py - center) * s + dp(.6f) * pressure + dp(1.1f) * bend;
            if (first) path.moveTo(dx, dy); else path.lineTo(dx, dy);
        }

        private void arrowPoint(float dx, float dy, int side, boolean first) {
            float center = getWidth() / 2f;
            switch (side) {
                case 0: point(arrow, center + dx, center + dy, first); break;
                case 1: point(arrow, center - dy, center + dx, first); break;
                case 2: point(arrow, center - dx, center - dy, first); break;
                default: point(arrow, center + dy, center - dx, first); break;
            }
        }

        @Override void update(float dx, float dy) {
            x = dx; y = dy;
            long mask = 0;
            if (Math.hypot(dx, dy) > .10) {
                if (dx < -.35f * Math.abs(dy)) mask |= 1L << 12;
                if (dx > .35f * Math.abs(dy))  mask |= 1L << 14;
                if (dy < -.35f * Math.abs(dx)) mask |= 1L << 13;
                if (dy > .35f * Math.abs(dx))  mask |= 1L << 15;
            }
            buttons = (buttons & ~(15L << 12)) | mask;
            publish();
            setPressed(mask != 0);
            for (int i = 0; i < 4; i++) tips[i].set((mask & (1L << (12 + (i + 1) % 4))) != 0);
            invalidate();
        }

        @Override protected void onDraw(Canvas c) {
            if (getWidth() == 0) return;
            pressure = 0;
            for (PressDepth tip : tips) pressure = Math.max(pressure, tip.amount);
            float w = getWidth(), a = w * .34f, b = w * .66f, l = dp(4), r = w - l;
            cross.reset();
            point(cross, a, l, true); point(cross, b, l, false); point(cross, b, a, false);
            point(cross, r, a, false); point(cross, r, b, false); point(cross, b, b, false);
            point(cross, b, r, false); point(cross, a, r, false); point(cross, a, b, false);
            point(cross, l, b, false); point(cross, l, a, false); point(cross, a, a, false);
            cross.close();

            // Obsidian lacquer fill
            paint.setStyle(Paint.Style.FILL);
            paint.setShader(new LinearGradient(0, l, 0, r, LACQUER_TOP, LACQUER_BOT, Shader.TileMode.CLAMP));
            c.drawPath(cross, paint);
            paint.setShader(null);

            // Outer forged-gold border
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(dp(1.25f));
            paint.setColor(isPressed() ? GOLD_ACTIVE : GOLD_EDGE);
            c.drawPath(cross, paint);

            // Center engraved Kamura diamond
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(dp(.85f));
            paint.setColor(GOLD_INNER);
            drawDiamond(c, w / 2f, w / 2f, w * .075f, paint);

            // 4 directional gold arrowheads
            for (int i = 0; i < 4; i++) {
                arrow.reset();
                arrowPoint(0, -w * .38f, i, true);
                arrowPoint(-w * .075f, -w * .265f, i, false);
                arrowPoint(w * .075f, -w * .265f, i, false);
                arrow.close();
                int bit = 12 + (i + 1) % 4;
                boolean on = (buttons & (1L << bit)) != 0;
                paint.setStyle(Paint.Style.FILL);
                paint.setColor(on ? GOLD_ACTIVE : TEXT_IDLE);
                c.drawPath(arrow, paint);
            }
        }
    }
}
