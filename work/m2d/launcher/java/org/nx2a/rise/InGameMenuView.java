package org.nx2a.rise;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.os.SystemClock;
import android.text.Layout;
import android.text.StaticLayout;
import android.text.TextPaint;
import android.text.TextUtils;
import android.view.DisplayCutout;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import java.util.ArrayList;
import java.util.List;

/** Monster Hunter Rise styled in-game settings menu (same visual language & game assets as LauncherView).
 *  Lives inside LauncherActivity's non-focusable HUD Dialog so opening/closing NEVER triggers OutOfFocus
 *  and NEVER pauses the game: audio and video keep running live behind it. */
final class InGameMenuView extends View {
    private static final int GOLD     = 0xFFD9B864;
    private static final int GOLD_DIM = 0xFF8C7647;
    private static final int INK      = 0xFFF1E6CB;
    private static final int MUTED    = 0xFFA79E8A;
    private static final int PANEL    = 0xEC0A0C11;
    private static final int RED      = 0xFFD84040;

    // Live native setting keys (front_android.cumul.c nativeApplySetting)
    static final int KEY_DOCKED       = 1;
    static final int KEY_FG           = 2;
    static final int KEY_RATE         = 3;
    static final int KEY_LOWLAT       = 4;
    static final int KEY_FPS          = 5;
    static final int KEY_OVERLAY      = 6;
    static final int KEY_RUMBLE       = 7;
    static final int KEY_VOLUME       = 8;
    static final int KEY_OPACITY      = 9;
    static final int KEY_RE_AO        = 10;
    static final int KEY_RE_DYNSHADOW = 11;
    static final int KEY_RE_SWAY      = 12;
    static final int KEY_RE_DRAWDIST  = 13;
    static final int KEY_RE_LOD       = 14;
    static final int KEY_RE_EFFECTS   = 15;

    // Switch DM_BTN_* bit masks (dm_input.h) for physical gamepad navigation
    private static final int BTN_A     = 1 << 0;
    private static final int BTN_B     = 1 << 1;
    private static final int BTN_L     = 1 << 6;
    private static final int BTN_R     = 1 << 7;
    private static final int BTN_ZL    = 1 << 8;
    private static final int BTN_ZR    = 1 << 9;
    private static final int BTN_LEFT  = 1 << 12;
    private static final int BTN_UP    = 1 << 13;
    private static final int BTN_RIGHT = 1 << 14;
    private static final int BTN_DOWN  = 1 << 15;

    interface Host {
        void onMenuClosed();
        void onRequestEditLayout();
        void onSettingsChanged();
        void onExitGame();
    }

    private final Context ctx;
    private final Host host;
    private final SharedPreferences touchPrefs;
    private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
    private final TextPaint tp = new TextPaint(Paint.ANTI_ALIAS_FLAG);
    private Typeface fTitle = Typeface.create(Typeface.SERIF, Typeface.BOLD), fBody = Typeface.DEFAULT;
    private Bitmap frame, common;

    private float W, H, u, safeL, safeR;
    private boolean wantOpen;
    private float open;
    private long lastDraw;
    private int tab, builtTab = -1;
    private int padSel = -1; // highlighted row for physical controller navigation
    private boolean confirmExit;
    private int confirmBtnSel = 0; // 0=Cancel, 1=Exit (for gamepad nav in confirm dialog)
    private int savedVolumeBeforeMute = 100;
    private int liveFps10 = -1;

    // Live native state snapshot from nativeGetLiveSettings(int[16])
    private final int[] live = new int[16];

    // Touch state
    private int down = -1;
    private float dx, dy, scroll, scrollMax, dragY0, scroll0;
    private boolean dragging;
    private Slider activeSlider;
    private String toast; private long toastAt;

    private final RectF rPanel = new RectF(), rClose = new RectF(), rBody = new RectF();
    private final RectF[] rTabs = {new RectF(), new RectF(), new RectF(), new RectF()};
    private final RectF rConfirmCard = new RectF(), rConfirmCancel = new RectF(), rConfirmOk = new RectF();
    private final List<Row> rows = new ArrayList<>();

    InGameMenuView(Context ctx, Host host) {
        super(ctx);
        this.ctx = ctx;
        this.host = host;
        this.touchPrefs = ctx.getSharedPreferences(TouchOverlay.PREFS_NAME, Context.MODE_PRIVATE);
        setFocusable(false);
        setVisibility(GONE);
        loadGameAssets();
    }

    private void loadGameAssets() {
        GameAssets assets = new GameAssets(ctx.getFilesDir());
        assets.load();
        frame = assets.frame;
        common = assets.common;
        if (assets.title != null) { fTitle = assets.title; fBody = assets.title; }
    }

    boolean isOpen() { return wantOpen; }

    void setLiveFps10(int fps10) {
        if (fps10 == liveFps10) return;
        liveFps10 = fps10;
        if (wantOpen && getVisibility() == VISIBLE) invalidate();
    }

    void openMenu() {
        if (wantOpen) return;
        refreshLive();
        if (live[7] > 0) savedVolumeBeforeMute = live[7];
        wantOpen = true;
        confirmExit = false;
        padSel = -1;
        builtTab = -1;
        scroll = 0;
        lastDraw = 0;
        setVisibility(VISIBLE);
        bringToFront();
        haptic();
        invalidate();
    }

    void closeMenu() {
        if (!wantOpen) return;
        wantOpen = false;
        confirmExit = false;
        activeSlider = null;
        dragging = false;
        down = -1;
        lastDraw = 0;
        haptic();
        invalidate();
        if (host != null) host.onMenuClosed();
    }

    /** Handle Android Back press while menu is open. Returns true if consumed. */
    boolean handleBack() {
        if (!wantOpen) return false;
        if (confirmExit) { confirmExit = false; haptic(); invalidate(); return true; }
        closeMenu();
        return true;
    }

    /** Handle physical controller keys routed from front_android.cumul.c while menu is open. */
    void onPadKeys(int mask) {
        if (!wantOpen || mask == 0) return;
        if (confirmExit) {
            if ((mask & (BTN_LEFT | BTN_RIGHT)) != 0) { confirmBtnSel = 1 - confirmBtnSel; haptic(); invalidate(); }
            else if ((mask & BTN_B) != 0) { confirmExit = false; haptic(); invalidate(); }
            else if ((mask & BTN_A) != 0) {
                haptic();
                if (confirmBtnSel == 1) { confirmExit = false; if (host != null) host.onExitGame(); }
                else { confirmExit = false; invalidate(); }
            }
            return;
        }
        if ((mask & BTN_B) != 0) { closeMenu(); return; }
        if ((mask & (BTN_L | BTN_ZL)) != 0) { switchTab((tab + 3) % 4); padSel = 0; return; }
        if ((mask & (BTN_R | BTN_ZR)) != 0) { switchTab((tab + 1) % 4); padSel = 0; return; }
        buildRows();
        if (rows.isEmpty()) return;
        if ((mask & BTN_UP) != 0) {
            padSel = padSel <= 0 ? rows.size() - 1 : padSel - 1;
            ensureRowVisible(padSel); haptic(); invalidate();
        } else if ((mask & BTN_DOWN) != 0) {
            padSel = (padSel + 1) % rows.size();
            ensureRowVisible(padSel); haptic(); invalidate();
        } else if ((mask & (BTN_LEFT | BTN_RIGHT)) != 0) {
            if (padSel < 0) padSel = 0;
            if (padSel < rows.size() && rows.get(padSel).step((mask & BTN_RIGHT) != 0 ? 1 : -1)) { haptic(); invalidate(); }
        } else if ((mask & BTN_A) != 0) {
            if (padSel < 0) padSel = 0;
            if (padSel < rows.size() && rows.get(padSel).activate()) { haptic(); invalidate(); }
        }
    }

    private void switchTab(int next) {
        if (tab == next) return;
        tab = next; builtTab = -1; scroll = 0; activeSlider = null; haptic(); invalidate();
    }

    private void ensureRowVisible(int idx) {
        if (idx < 0 || idx >= rows.size()) return;
        float y = 0;
        for (int i = 0; i < idx; i++) y += rows.get(i).h;
        float rh = rows.get(idx).h;
        if (y < scroll) scroll = y;
        else if (y + rh > scroll + rBody.height()) scroll = Math.max(0, y + rh - rBody.height());
    }

    private void refreshLive() {
        LauncherActivity.nativeGetLiveSettings(live);
    }

    private void applyNative(int key, int val) {
        LauncherActivity.nativeApplySetting(key, val);
        refreshLive();
        if (host != null) host.onSettingsChanged();
        invalidate();
    }

    private void toast(String s) { toast = s; toastAt = SystemClock.uptimeMillis(); invalidate(); }
    private void haptic() { if (live[6] != 0) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY); }

    @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
        W = w; H = h; u = h / 1080f;
        WindowInsets in = getRootWindowInsets(); DisplayCutout dc = in != null ? in.getDisplayCutout() : null;
        safeL = Math.max(56 * u, (dc != null ? dc.getSafeInsetLeft() : 0) + 24 * u);
        safeR = Math.max(56 * u, (dc != null ? dc.getSafeInsetRight() : 0) + 24 * u);
        float pw = Math.min(W - safeL - safeR - 36 * u, 1520 * u), ph = Math.min(H - 80 * u, 880 * u);
        rPanel.set((W - pw) / 2f, (H - ph) / 2f, (W + pw) / 2f, (H + ph) / 2f);
        builtTab = -1;
    }

    private static float ease(float x) { return 1 - (1 - x) * (1 - x) * (1 - x); }

    @Override protected void onDraw(Canvas c) {
        if (W <= 0 || H <= 0) return;
        long now = SystemClock.uptimeMillis();
        float dt = lastDraw == 0 ? 0.016f : Math.min(0.05f, (now - lastDraw) / 1000f);
        lastDraw = now;

        float target = wantOpen ? 1f : 0f;
        if (Math.abs(open - target) > 0.001f) {
            open += (wantOpen ? 1 : -1) * dt / 0.18f;
            open = Math.max(0f, Math.min(1f, open));
            postInvalidateOnAnimation();
        } else {
            open = target;
            if (!wantOpen) { setVisibility(GONE); return; }
        }

        float a = ease(open);
        // Subtle live backdrop dim so the running game stays visible behind the menu
        p.setShader(null);
        p.setStyle(Paint.Style.FILL);
        p.setColor(Color.argb((int) (136 * a), 4, 6, 10));
        c.drawRect(0, 0, W, H, p);

        RectF r = new RectF(rPanel);
        r.offset(0, (1f - a) * 30 * u);
        drawFrame(c, r, a);

        // Tabs on the left (same style & crimson corner brackets as LauncherView)
        float tx = r.left + 68 * u, ty = r.top + 194 * u;
        String[] TABS = {
            Tr.s("Gráficos", "Graphics"),
            Tr.s("Controles", "Controls"),
            Tr.s("Áudio", "Audio"),
            Tr.s("Jogo", "Game")
        };
        for (int i = 0; i < TABS.length; i++) {
            RectF b = rTabs[i];
            b.set(tx - 18 * u, ty + i * 94 * u - 50 * u, tx + 246 * u, ty + i * 94 * u + 26 * u);
            boolean sel = i == tab;
            if (sel) {
                p.setColor(0x26D9B864); p.setAlpha((int) (0x26 * a)); c.drawRect(b, p);
                brackets(c, b, a);
            }
            tp.setTypeface(fTitle); tp.setTextAlign(Paint.Align.LEFT); tp.setTextSize(34 * u);
            tp.setColor(sel ? GOLD : MUTED); tp.setAlpha((int) (255 * a));
            c.drawText(TABS[i], tx + 8 * u, ty + i * 94 * u, tp);
        }

        // Vertical gold divider between tabs and content
        p.setColor(GOLD_DIM); p.setAlpha((int) (120 * a)); p.setStrokeWidth(1.2f * u);
        c.drawLine(tx + 276 * u, r.top + 148 * u, tx + 276 * u, r.bottom - 56 * u, p);

        // Scrollable rows body
        rBody.set(tx + 314 * u, r.top + 138 * u, r.right - 68 * u, r.bottom - 34 * u);
        buildRows();
        c.save(); c.clipRect(rBody);
        float y = rBody.top - scroll, total = 0;
        for (int i = 0; i < rows.size(); i++) {
            Row w = rows.get(i);
            w.top = y;
            if (i == padSel && !confirmExit) {
                RectF hi = new RectF(rBody.left - 8 * u, y + 6 * u, rBody.right + 8 * u, y + w.h - 8 * u);
                p.setColor(0x1FD9B864); p.setAlpha((int) (0x1F * a)); c.drawRect(hi, p);
                brackets(c, hi, a * 0.9f);
            }
            w.draw(c, rBody.left, y, rBody.width(), a);
            y += w.h; total += w.h;
        }
        c.restore();
        scrollMax = Math.max(0, total - rBody.height());
        if (scroll > scrollMax) scroll = scrollMax;
        scrollHint(c, a);

        if (confirmExit) drawConfirmExit(c, a);
        if (toast != null) {
            drawToast(c, now);
            if (toast != null) postInvalidateOnAnimation();
        }
    }

    private void drawFrame(Canvas c, RectF r, float a) {
        p.setShader(null); p.setStyle(Paint.Style.FILL);
        p.setColor(PANEL); p.setAlpha((int) (Color.alpha(PANEL) * a)); c.drawRect(r, p);
        p.setShader(new LinearGradient(0, r.top, 0, r.top + 160 * u, 0x22D9B864, 0x00D9B864, Shader.TileMode.CLAMP));
        p.setAlpha((int) (255 * a)); c.drawRect(r, p); p.setShader(null);

        p.setStyle(Paint.Style.STROKE); p.setColor(GOLD_DIM); p.setAlpha((int) (255 * a)); p.setStrokeWidth(2 * u);
        c.drawRect(r.left + 6 * u, r.top + 6 * u, r.right - 6 * u, r.bottom - 6 * u, p);
        p.setStrokeWidth(1.2f * u); p.setAlpha((int) (150 * a));
        c.drawRect(r.left + 13 * u, r.top + 13 * u, r.right - 13 * u, r.bottom - 13 * u, p);
        p.setStyle(Paint.Style.FILL); p.setAlpha(255);

        if (frame != null) {
            Rect src = new Rect(0, 70, 35, 105); float k = 2.4f * u * 35;
            for (int i = 0; i < 4; i++) {
                c.save();
                float x = (i & 1) == 0 ? r.left : r.right, y = (i & 2) == 0 ? r.top : r.bottom;
                c.translate(x, y); c.scale((i & 1) == 0 ? 1 : -1, (i & 2) == 0 ? 1 : -1);
                p.setAlpha((int) (255 * a));
                c.drawBitmap(frame, src, new RectF(-3 * u, -3 * u, k - 3 * u, k - 3 * u), p);
                c.restore();
            }
            p.setAlpha(255);
        }

        // Title + live status badge (FPS · resolution · version)
        tp.setTypeface(fTitle); tp.setTextAlign(Paint.Align.LEFT); tp.setTextSize(44 * u); tp.setColor(INK); tp.setAlpha((int) (255 * a));
        c.drawText(Tr.s("Menu do jogo", "In-Game Menu"), r.left + 68 * u, r.top + 90 * u, tp);

        StringBuilder badge = new StringBuilder();
        if (liveFps10 >= 0) badge.append((liveFps10 + 5) / 10).append(" FPS · ");
        badge.append(live[0] != 0 ? "1080p" : "720p").append(" · ").append(Model.PORT);
        tp.setTypeface(fBody); tp.setTextAlign(Paint.Align.RIGHT); tp.setTextSize(23 * u); tp.setColor(MUTED); tp.setAlpha((int) (220 * a));
        c.drawText(badge.toString(), r.right - 138 * u, r.top + 84 * u, tp);

        // Header divider
        p.setShader(new LinearGradient(r.left + 60 * u, 0, r.right - 60 * u, 0, new int[]{0x00D9B864, 0xC0D9B864, 0x00D9B864}, null, Shader.TileMode.CLAMP));
        p.setAlpha((int) (255 * a)); p.setStrokeWidth(1.5f * u);
        c.drawLine(r.left + 60 * u, r.top + 120 * u, r.right - 60 * u, r.top + 120 * u, p);
        p.setShader(null);

        // Close diamond button
        float cx = r.right - 76 * u, cy = r.top + 74 * u;
        rClose.set(cx - 36 * u, cy - 36 * u, cx + 36 * u, cy + 36 * u);
        p.setColor(down == 103 ? 0xFFFFF3D0 : GOLD); p.setAlpha((int) (255 * a));
        p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(2 * u);
        diamondShape(c, cx, cy, 29 * u, p, false);
        p.setStrokeWidth(3 * u); p.setStrokeCap(Paint.Cap.ROUND);
        float k = 10 * u;
        c.drawLine(cx - k, cy - k, cx + k, cy + k, p);
        c.drawLine(cx - k, cy + k, cx + k, cy - k, p);
        p.setStyle(Paint.Style.FILL);
    }

    private void drawConfirmExit(Canvas c, float a) {
        p.setShader(null); p.setStyle(Paint.Style.FILL);
        p.setColor(Color.argb((int) (165 * a), 0, 0, 0));
        c.drawRect(0, 0, W, H, p);

        float cw = Math.min(W - safeL - safeR - 80 * u, 760 * u), ch = 350 * u;
        rConfirmCard.set((W - cw) / 2f, (H - ch) / 2f, (W + cw) / 2f, (H + ch) / 2f);
        p.setColor(0xF60A0C11); p.setAlpha((int) (246 * a)); c.drawRect(rConfirmCard, p);
        p.setShader(new LinearGradient(0, rConfirmCard.top, 0, rConfirmCard.top + 110 * u, 0x26D9B864, 0x00D9B864, Shader.TileMode.CLAMP));
        p.setAlpha((int) (255 * a)); c.drawRect(rConfirmCard, p); p.setShader(null);

        p.setStyle(Paint.Style.STROKE); p.setColor(GOLD_DIM); p.setAlpha((int) (255 * a)); p.setStrokeWidth(2 * u);
        c.drawRect(rConfirmCard.left + 6 * u, rConfirmCard.top + 6 * u, rConfirmCard.right - 6 * u, rConfirmCard.bottom - 6 * u, p);
        p.setStrokeWidth(1.2f * u); p.setAlpha((int) (140 * a));
        c.drawRect(rConfirmCard.left + 13 * u, rConfirmCard.top + 13 * u, rConfirmCard.right - 13 * u, rConfirmCard.bottom - 13 * u, p);
        p.setStyle(Paint.Style.FILL);

        if (frame != null) {
            Rect src = new Rect(0, 70, 35, 105); float k = 2.0f * u * 35;
            for (int i = 0; i < 4; i++) {
                c.save();
                float x = (i & 1) == 0 ? rConfirmCard.left : rConfirmCard.right;
                float y = (i & 2) == 0 ? rConfirmCard.top : rConfirmCard.bottom;
                c.translate(x, y); c.scale((i & 1) == 0 ? 1 : -1, (i & 2) == 0 ? 1 : -1);
                p.setAlpha((int) (255 * a));
                c.drawBitmap(frame, src, new RectF(-3 * u, -3 * u, k - 3 * u, k - 3 * u), p);
                c.restore();
            }
            p.setAlpha(255);
        }

        tp.setTypeface(fTitle); tp.setTextAlign(Paint.Align.CENTER); tp.setTextSize(38 * u); tp.setColor(INK); tp.setAlpha((int) (255 * a));
        c.drawText(Tr.s("Sair do jogo?", "Exit game?"), W / 2f, rConfirmCard.top + 92 * u, tp);
        tp.setTypeface(fBody); tp.setTextSize(25 * u); tp.setColor(MUTED); tp.setAlpha((int) (235 * a));
        c.drawText(Tr.s("Qualquer progresso não salvo será perdido.", "Any unsaved progress will be lost."), W / 2f, rConfirmCard.top + 152 * u, tp);

        float bw = 240 * u, bh = 62 * u, gap = 28 * u, by = rConfirmCard.bottom - 98 * u;
        rConfirmCancel.set(W / 2f - bw - gap / 2f, by, W / 2f - gap / 2f, by + bh);
        rConfirmOk.set(W / 2f + gap / 2f, by, W / 2f + bw + gap / 2f, by + bh);

        plate(c, rConfirmCancel, down == 301 || confirmBtnSel == 0, a);
        plate(c, rConfirmOk, down == 302 || confirmBtnSel == 1, a);
        if (confirmBtnSel == 0) brackets(c, rConfirmCancel, a); else brackets(c, rConfirmOk, a);

        tp.setTypeface(fBody); tp.setTextSize(26 * u); tp.setTextAlign(Paint.Align.CENTER);
        tp.setColor(INK); tp.setAlpha((int) (255 * a));
        c.drawText(Tr.s("Cancelar", "Cancel"), rConfirmCancel.centerX(), rConfirmCancel.centerY() + 9 * u, tp);
        tp.setColor(0xFFFFD6CE); tp.setAlpha((int) (255 * a));
        c.drawText(Tr.s("Sair", "Exit"), rConfirmOk.centerX(), rConfirmOk.centerY() + 9 * u, tp);
    }

    private void plate(Canvas c, RectF r, boolean sel, float a) {
        if (common == null) {
            p.setStyle(Paint.Style.FILL); p.setColor(sel ? 0xFF705731 : 0xFF2F2F2F); p.setAlpha((int) (255 * a)); c.drawRect(r, p);
            p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(2 * u); p.setColor(sel ? GOLD : 0xFF656769); p.setAlpha((int) (255 * a)); c.drawRect(r, p);
            p.setStyle(Paint.Style.FILL); return;
        }
        int sx = sel ? 70 : 42, sy = 258; float k = r.height() / 39f, cw = Math.min(26 * k, r.width() / 2f);
        Rect half = new Rect(sx, sy, sx + 26, sy + 39), body = new Rect(sx + 23, sy, sx + 25, sy + 39);
        p.setAlpha((int) (255 * a));
        if (r.width() > 2 * cw) c.drawBitmap(common, body, new RectF(r.left + cw - 1, r.top, r.right - cw + 1, r.bottom), p);
        c.drawBitmap(common, half, new RectF(r.left, r.top, r.left + cw, r.bottom), p);
        c.save(); c.scale(-1, 1, r.right - cw / 2f, 0);
        c.drawBitmap(common, half, new RectF(r.right - cw, r.top, r.right, r.bottom), p); c.restore();
        p.setAlpha(255);
    }

    private static void diamondShape(Canvas c, float x, float y, float r, Paint q, boolean fill) {
        Path d = new Path(); d.moveTo(x, y - r); d.lineTo(x + r, y); d.lineTo(x, y + r); d.lineTo(x - r, y); d.close();
        Paint.Style st = q.getStyle(); if (fill) q.setStyle(Paint.Style.FILL); c.drawPath(d, q); q.setStyle(st);
    }

    private void brackets(Canvas c, RectF b, float a) {
        p.setColor(RED); p.setAlpha((int) (240 * a)); p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(3 * u); float k = 15 * u;
        Path q = new Path();
        q.moveTo(b.left, b.top + k); q.lineTo(b.left, b.top); q.lineTo(b.left + k, b.top);
        q.moveTo(b.right - k, b.top); q.lineTo(b.right, b.top); q.lineTo(b.right, b.top + k);
        q.moveTo(b.right, b.bottom - k); q.lineTo(b.right, b.bottom); q.lineTo(b.right - k, b.bottom);
        q.moveTo(b.left + k, b.bottom); q.lineTo(b.left, b.bottom); q.lineTo(b.left, b.bottom - k);
        c.drawPath(q, p); p.setStyle(Paint.Style.FILL);
    }

    private void scrollHint(Canvas c, float a) {
        if (scrollMax <= 0) return;
        float f = 52 * u;
        if (scroll < scrollMax) {
            p.setShader(new LinearGradient(0, rBody.bottom - f, 0, rBody.bottom, 0x000A0C11, 0xF20A0C11, Shader.TileMode.CLAMP));
            p.setAlpha((int) (255 * a)); c.drawRect(rBody.left, rBody.bottom - f, rBody.right, rBody.bottom + 2 * u, p);
        }
        if (scroll > 0) {
            p.setShader(new LinearGradient(0, rBody.top, 0, rBody.top + f, 0xF20A0C11, 0x000A0C11, Shader.TileMode.CLAMP));
            p.setAlpha((int) (255 * a)); c.drawRect(rBody.left, rBody.top - 2 * u, rBody.right, rBody.top + f, p);
        }
        p.setShader(null);
        float h = rBody.height(), bh = Math.max(56 * u, h * h / (h + scrollMax));
        float by = rBody.top + (h - bh) * scroll / scrollMax, bx = rBody.right + 28 * u;
        p.setColor(GOLD_DIM); p.setAlpha((int) (70 * a)); c.drawRoundRect(bx - 2 * u, rBody.top, bx + 2 * u, rBody.bottom, 2 * u, 2 * u, p);
        p.setColor(GOLD); p.setAlpha((int) (200 * a)); c.drawRoundRect(bx - 2 * u, by, bx + 2 * u, by + bh, 2 * u, 2 * u, p);
    }

    private void drawToast(Canvas c, long now) {
        float k = (now - toastAt) / 1000f; if (k > 2.6f) { toast = null; return; }
        float a = Math.min(1, Math.min(k / 0.18f, (2.6f - k) / 0.35f));
        tp.setTypeface(fBody); tp.setTextSize(26 * u); tp.setTextAlign(Paint.Align.CENTER);
        float w = tp.measureText(toast) + 76 * u, y = H - 90 * u;
        RectF r = new RectF(W / 2f - w / 2f, y - 44 * u, W / 2f + w / 2f, y + 20 * u);
        p.setColor(0xE80A0C11); p.setAlpha((int) (232 * a)); c.drawRoundRect(r, 6 * u, 6 * u, p);
        p.setStyle(Paint.Style.STROKE); p.setColor(GOLD_DIM); p.setAlpha((int) (255 * a)); p.setStrokeWidth(1.5f * u);
        c.drawRoundRect(r, 6 * u, 6 * u, p); p.setStyle(Paint.Style.FILL);
        tp.setColor(INK); tp.setAlpha((int) (255 * a)); c.drawText(toast, W / 2f, y - 2 * u, tp);
    }

    // ---------------- Rows (matching LauncherView) ----------------
    private abstract class Row {
        String label, desc; float h = 100 * u, top;
        Row(String l, String d) { label = l; desc = d; }
        void draw(Canvas c, float x, float y, float w, float a) {
            boolean plain = desc == null; if (plain) h = 100 * u;
            tp.setTypeface(fBody); tp.setTextAlign(Paint.Align.LEFT); tp.setTextSize(29 * u);
            tp.setColor(enabled() ? INK : MUTED); tp.setAlpha((int) (255 * a));
            c.drawText(label, x, y + (plain ? 60 : 44) * u, tp);
            if (desc != null) {
                tp.setTextSize(21 * u); tp.setColor(MUTED); tp.setAlpha((int) (225 * a));
                StaticLayout l = StaticLayout.Builder.obtain(desc, 0, desc.length(), tp, (int) Math.max(200 * u, w - controlWidth() - 44 * u))
                    .setMaxLines(2).setEllipsize(TextUtils.TruncateAt.END).setLineSpacing(3 * u, 1).build();
                c.save(); c.translate(x, y + 58 * u); l.draw(c); c.restore();
                h = Math.max(114 * u, 58 * u + l.getHeight() + 24 * u);
            }
            p.setColor(GOLD_DIM); p.setAlpha((int) (60 * a)); p.setStrokeWidth(1 * u);
            c.drawLine(x, y + h - 2 * u, x + w, y + h - 2 * u, p);
            control(c, x + w, y + (plain ? 50 : 56) * u, a);
        }
        boolean enabled() { return true; }
        float controlWidth() { return 0; }
        abstract void control(Canvas c, float right, float cy, float a);
        abstract boolean tap(float x, float y);
        boolean step(int dir) { return false; }
        boolean activate() { return false; }
    }

    private final class Choice extends Row {
        final String[] opts;
        final java.util.function.IntSupplier get;
        final java.util.function.IntConsumer set;
        final java.util.function.BooleanSupplier on;
        final RectF[] hit;

        Choice(String l, String d, String[] o, java.util.function.IntSupplier g, java.util.function.IntConsumer s, java.util.function.BooleanSupplier on) {
            super(l, d); opts = o; get = g; set = s; this.on = on;
            hit = new RectF[o.length]; for (int i = 0; i < o.length; i++) hit[i] = new RectF();
        }
        @Override boolean enabled() { return on == null || on.getAsBoolean(); }
        @Override float controlWidth() {
            tp.setTypeface(fBody); tp.setTextSize(24 * u); float w = 0;
            for (String o : opts) w += Math.max(142 * u, tp.measureText(o) + 70 * u) + 12 * u;
            return w;
        }
        @Override void control(Canvas c, float right, float cy, float a) {
            tp.setTypeface(fBody); tp.setTextSize(24 * u); tp.setTextAlign(Paint.Align.CENTER);
            float x = right; int sel = get.getAsInt(); boolean en = enabled();
            for (int i = opts.length - 1; i >= 0; i--) {
                float w = Math.max(142 * u, tp.measureText(opts[i]) + 70 * u);
                RectF b = hit[i]; b.set(x - w, cy - 30 * u, x, cy + 30 * u); x -= w + 12 * u;
                boolean s = i == sel;
                plate(c, b, s, a * (en ? 1 : 0.5f));
                tp.setColor(s ? 0xFFFFF1D2 : en ? 0xFFB9B2A2 : MUTED);
                tp.setAlpha((int) ((en ? 255 : 150) * a));
                tp.setShadowLayer(3 * u, 0, 1 * u, 0xC0000000);
                c.drawText(opts[i], b.centerX(), cy + 8 * u, tp);
                tp.clearShadowLayer();
            }
        }
        @Override boolean tap(float x, float y) {
            if (!enabled()) return false;
            for (int i = 0; i < hit.length; i++) if (hit[i].contains(x, y) && i != get.getAsInt()) { set.accept(i); return true; }
            return false;
        }
        @Override boolean step(int dir) {
            if (!enabled()) return false;
            int cur = get.getAsInt(), nxt = (cur + dir + opts.length) % opts.length;
            if (nxt != cur) { set.accept(nxt); return true; }
            return false;
        }
        @Override boolean activate() { return step(1); }
    }

    private final class Slider extends Row {
        final int min, max, step;
        final java.util.function.IntSupplier get;
        final java.util.function.IntConsumer set;
        final RectF track = new RectF();

        Slider(String l, String d, int min, int max, int step, java.util.function.IntSupplier g, java.util.function.IntConsumer s) {
            super(l, d); this.min = min; this.max = max; this.step = step; get = g; set = s;
        }
        @Override float controlWidth() { return 540 * u; }
        @Override void control(Canvas c, float right, float cy, float a) {
            float w = 400 * u;
            track.set(right - w - 126 * u, cy - 32 * u, right - 126 * u, cy + 32 * u);
            int val = Math.max(min, Math.min(max, get.getAsInt()));
            float k = (val - min) / (float) Math.max(1, max - min), kx = track.left + k * track.width();
            p.setColor(0x50000000); p.setAlpha((int) (140 * a));
            c.drawRoundRect(track.left, cy - 4 * u, track.right, cy + 4 * u, 4 * u, 4 * u, p);
            p.setColor(GOLD); p.setAlpha((int) (255 * a));
            c.drawRoundRect(track.left, cy - 4 * u, kx, cy + 4 * u, 4 * u, 4 * u, p);
            diamondShape(c, kx, cy, 15 * u, p, true);
            tp.setTypeface(fBody); tp.setTextSize(25 * u); tp.setTextAlign(Paint.Align.RIGHT); tp.setColor(INK); tp.setAlpha((int) (255 * a));
            c.drawText(val + "%", right, cy + 8 * u, tp);
        }
        @Override boolean tap(float x, float y) { if (!track.contains(x, y)) return false; drag(x); return true; }
        void drag(float x) {
            float k = Math.max(0, Math.min(1, (x - track.left) / track.width()));
            int v = min + Math.round(k * (max - min) / step) * step;
            v = Math.max(min, Math.min(max, v));
            if (v != get.getAsInt()) set.accept(v);
        }
        @Override boolean step(int dir) {
            int cur = get.getAsInt(), v = Math.max(min, Math.min(max, cur + dir * step));
            if (v != cur) { set.accept(v); return true; }
            return false;
        }
    }

    private final class Button extends Row {
        final java.util.function.Supplier<String> text;
        final Runnable go;
        final boolean highlight;
        final RectF b = new RectF();

        Button(String l, String d, java.util.function.Supplier<String> t, Runnable g, boolean highlight) {
            super(l, d); text = t; go = g; this.highlight = highlight;
        }
        @Override float controlWidth() {
            String s = text.get(); if (s == null) return 0;
            tp.setTypeface(fBody); tp.setTextSize(24 * u);
            return Math.max(180 * u, tp.measureText(s) + 80 * u);
        }
        @Override void control(Canvas c, float right, float cy, float a) {
            String s = text.get(); if (s == null) return;
            tp.setTypeface(fBody); tp.setTextSize(24 * u); tp.setTextAlign(Paint.Align.CENTER);
            float w = Math.max(180 * u, tp.measureText(s) + 80 * u);
            b.set(right - w, cy - 30 * u, right, cy + 30 * u);
            plate(c, b, highlight, a);
            tp.setColor(highlight ? 0xFFFFF3D4 : GOLD); tp.setAlpha((int) (255 * a));
            tp.setShadowLayer(3 * u, 0, 1 * u, 0xC0000000);
            c.drawText(s, b.centerX(), cy + 8 * u, tp);
            tp.clearShadowLayer();
        }
        @Override boolean tap(float x, float y) { if (go == null || !b.contains(x, y)) return false; go.run(); return true; }
        @Override boolean activate() { if (go == null) return false; go.run(); return true; }
    }

    private void buildRows() {
        if (builtTab == tab) return;
        builtTab = tab;
        rows.clear();
        refreshLive();
        if (tab == 0) {
            // Gráficos (all 100% live in-game switches!)
            rows.add(new Choice(Tr.s("Resolução", "Resolution"), Tr.s("Alterna entre modo portátil e dock ao vivo", "Switches handheld and docked mode live"),
                new String[]{"720p", "1080p"}, () -> live[0] != 0 ? 1 : 0, v -> applyNative(KEY_DOCKED, v), null));
            rows.add(new Choice(Tr.s("Geração de quadros", "Frame generation"), Tr.s("Gera quadros intermediários para 60 FPS", "Generates intermediate frames for 60 FPS"),
                new String[]{Tr.s("Desligada", "Off"), Tr.s("Ligada", "On")}, () -> live[1] != 0 ? 1 : 0, v -> applyNative(KEY_FG, v), null));
            rows.add(new Choice(Tr.s("Quadros por segundo", "Frames per second"), null,
                new String[]{"30", "60"}, () -> live[2] == 60 ? 1 : 0, v -> applyNative(KEY_RATE, v == 1 ? 60 : 30), () -> live[1] == 0));
            rows.add(new Choice(Tr.s("Baixa latência", "Low latency"), null,
                new String[]{Tr.s("Desligada", "Off"), Tr.s("Ligada", "On")}, () -> live[3] != 0 ? 1 : 0, v -> applyNative(KEY_LOWLAT, v), null));
            rows.add(new Choice(Tr.s("Mostrar FPS", "Show FPS"), null,
                new String[]{Tr.s("Não", "No"), Tr.s("Sim", "Yes")}, () -> live[4] != 0 ? 1 : 0, v -> applyNative(KEY_FPS, v), null));
            rows.add(new Choice(Tr.s("Oclusão de ambiente (AO)", "Ambient occlusion (AO)"), Tr.s("Sombras de contato no chão e objetos", "Contact shading on ground and geometry"),
                new String[]{Tr.s("Desligada", "Off"), Tr.s("Ligada", "On")}, () -> live[9] != 0 ? 1 : 0, v -> applyNative(KEY_RE_AO, v), null));
            rows.add(new Choice(Tr.s("Sombras dinâmicas", "Dynamic shadows"), Tr.s("Sombras de caçadores e monstros em movimento", "Shadows cast by moving characters and monsters"),
                new String[]{Tr.s("Desligadas", "Off"), Tr.s("Ligadas", "On")}, () -> live[10] != 0 ? 1 : 0, v -> applyNative(KEY_RE_DYNSHADOW, v), null));
            rows.add(new Choice(Tr.s("Movimento da folhagem", "Foliage sway"), null,
                new String[]{Tr.s("Desligado", "Off"), Tr.s("Ligado", "On")}, () -> live[11] != 0 ? 1 : 0, v -> applyNative(KEY_RE_SWAY, v), null));
            rows.add(new Choice(Tr.s("Distância de objetos", "Object draw distance"), null,
                new String[]{"75%", "100%"}, () -> live[12] >= 90 ? 1 : 0, v -> applyNative(KEY_RE_DRAWDIST, v == 1 ? 100 : 75), null));
            rows.add(new Choice(Tr.s("Detalhe dos modelos", "Model detail"), null,
                new String[]{Tr.s("Baixo", "Low"), Tr.s("Padrão", "Standard")}, () -> live[13] >= 90 ? 1 : 0, v -> applyNative(KEY_RE_LOD, v == 1 ? 100 : 75), null));
            rows.add(new Choice(Tr.s("Efeitos e partículas", "Effects & particles"), null,
                new String[]{Tr.s("Reduzido", "Reduced"), Tr.s("Padrão", "Standard")}, () -> live[14] == 0 ? 1 : 0, v -> applyNative(KEY_RE_EFFECTS, v == 1 ? 0 : 1), null));
        } else if (tab == 1) {
            // Controles
            String prefix = "touch." + touchPrefs.getInt("touchProfile", 0) + ".";
            rows.add(new Button(Tr.s("Alterar disposição dos controles", "Edit control layout"),
                Tr.s("Arraste para mover · toque curto para mudar o tamanho", "Drag to move · tap to resize individual buttons"),
                () -> Tr.s("Editar na tela", "Edit on screen"), () -> {
                    wantOpen = false; open = 0; setVisibility(GONE);
                    if (host != null) host.onRequestEditLayout();
                }, true));
            rows.add(new Choice(Tr.s("Controles na tela", "On-screen controls"), null,
                new String[]{Tr.s("Desligados", "Off"), Tr.s("Ligados", "On")}, () -> live[5] != 0 ? 1 : 0, v -> applyNative(KEY_OVERLAY, v), null));
            rows.add(new Choice(Tr.s("Layout dos botões", "Button layout"), null,
                new String[]{"Switch", "Xbox"}, () -> touchPrefs.getBoolean("xbox", false) ? 1 : 0,
                v -> { touchPrefs.edit().putBoolean("xbox", v == 1).apply(); if (host != null) host.onSettingsChanged(); invalidate(); }, null));
            rows.add(new Choice(Tr.s("Perfil de toque", "Touch profile"), null,
                new String[]{Tr.s("Padrão", "Default"), Tr.s("Compacto", "Compact"), Tr.s("Personalizado", "Custom")},
                () -> touchPrefs.getInt("touchProfile", 0),
                v -> { touchPrefs.edit().putInt("touchProfile", v).apply(); builtTab = -1; if (host != null) host.onSettingsChanged(); invalidate(); }, null));
            rows.add(new Slider(Tr.s("Opacidade", "Opacity"), null, 20, 90, 5,
                () -> touchPrefs.getInt(prefix + "opacity", 60),
                v -> { touchPrefs.edit().putInt(prefix + "opacity", v).apply(); applyNative(KEY_OPACITY, v); }));
            rows.add(new Slider(Tr.s("Tamanho dos controles", "Control size"), null, 70, 150, 5,
                () -> touchPrefs.getInt(prefix + "size", 100),
                v -> { touchPrefs.edit().putInt(prefix + "size", v).apply(); if (host != null) host.onSettingsChanged(); invalidate(); }));
            rows.add(new Slider(Tr.s("Sensibilidade de movimentação", "Movement sensitivity"), null, 25, 200, 5,
                () -> touchPrefs.getInt(prefix + "moveSensitivity", 100),
                v -> { touchPrefs.edit().putInt(prefix + "moveSensitivity", v).apply(); if (host != null) host.onSettingsChanged(); invalidate(); }));
            rows.add(new Slider(Tr.s("Sensibilidade da câmera", "Camera sensitivity"), null, 25, 200, 5,
                () -> touchPrefs.getInt(prefix + "cameraSensitivity", 100),
                v -> { touchPrefs.edit().putInt(prefix + "cameraSensitivity", v).apply(); if (host != null) host.onSettingsChanged(); invalidate(); }));
            rows.add(new Choice(Tr.s("Vibração", "Vibration"), null,
                new String[]{Tr.s("Desligada", "Off"), Tr.s("Ligada", "On")}, () -> live[6] != 0 ? 1 : 0, v -> applyNative(KEY_RUMBLE, v), null));
            rows.add(new Button(Tr.s("Restaurar disposição padrão", "Reset default layout"), null,
                () -> Tr.s("Restaurar", "Reset"), () -> {
                    TouchOverlay.resetCurrentProfile(touchPrefs);
                    applyNative(KEY_OPACITY, 60);
                    builtTab = -1;
                    toast(Tr.s("Disposição padrão restaurada", "Default layout restored"));
                }, false));
        } else if (tab == 2) {
            // Áudio
            rows.add(new Slider(Tr.s("Volume do jogo", "Game volume"), Tr.s("Ajusta o volume do áudio em tempo real", "Adjusts game audio volume in real time"),
                0, 100, 5, () -> live[7], v -> { if (v > 0) savedVolumeBeforeMute = v; applyNative(KEY_VOLUME, v); }));
            rows.add(new Choice(Tr.s("Silenciar áudio", "Mute audio"), null,
                new String[]{Tr.s("Não", "No"), Tr.s("Sim", "Yes")}, () -> live[7] == 0 ? 1 : 0,
                v -> applyNative(KEY_VOLUME, v == 1 ? 0 : Math.max(10, savedVolumeBeforeMute)), null));
        } else {
            // Jogo
            rows.add(new Button(Tr.s("Continuar jogando", "Resume game"), Tr.s("Fecha o menu e volta para a caçada", "Closes this menu and returns to the hunt"),
                () -> Tr.s("Continuar", "Resume"), this::closeMenu, true));
            rows.add(new Button(Tr.s("Sair do jogo", "Exit game"), Tr.s("Encerra o Monster Hunter Rise", "Closes Monster Hunter Rise"),
                () -> Tr.s("Sair", "Exit"), () -> { confirmExit = true; confirmBtnSel = 0; invalidate(); }, false));
        }
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        if (!wantOpen) return false;
        float x = e.getX(), y = e.getY();
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                dx = x; dy = y; dragging = false; activeSlider = null; dragY0 = y; scroll0 = scroll; down = -1; padSel = -1;
                if (confirmExit) {
                    if (rConfirmCancel.contains(x, y)) down = 301;
                    else if (rConfirmOk.contains(x, y)) down = 302;
                } else if (hitClose(x, y)) {
                    down = 103;
                } else if (rBody.contains(x, y)) {
                    for (Row w : rows) {
                        if (w instanceof Slider && ((Slider) w).track.contains(x, y)) {
                            activeSlider = (Slider) w;
                            activeSlider.drag(x);
                            break;
                        }
                    }
                }
                invalidate();
                return true;
            case MotionEvent.ACTION_MOVE:
                if (confirmExit) return true;
                if (activeSlider != null) { activeSlider.drag(x); invalidate(); return true; }
                if (dragging || Math.abs(y - dy) > 16 * u) {
                    dragging = true;
                    scroll = Math.max(0, Math.min(scrollMax, scroll0 - (y - dragY0)));
                    invalidate();
                }
                return true;
            case MotionEvent.ACTION_UP:
                int d = down; down = -1; invalidate();
                if (confirmExit) {
                    if (d == 301 && rConfirmCancel.contains(x, y)) { haptic(); confirmExit = false; invalidate(); }
                    else if (d == 302 && rConfirmOk.contains(x, y)) { haptic(); confirmExit = false; if (host != null) host.onExitGame(); }
                    else if (!rConfirmCard.contains(x, y)) { haptic(); confirmExit = false; invalidate(); }
                    return true;
                }
                if (activeSlider != null) { activeSlider = null; haptic(); return true; }
                if (dragging) { dragging = false; return true; }
                if (d == 103 && hitClose(x, y)) { closeMenu(); return true; }
                if (!rPanel.contains(x, y)) { closeMenu(); return true; }
                for (int i = 0; i < rTabs.length; i++) {
                    if (rTabs[i].contains(x, y)) { switchTab(i); return true; }
                }
                if (rBody.contains(x, y)) {
                    for (Row w : rows) if (w.tap(x, y)) { haptic(); return true; }
                }
                return true;
            case MotionEvent.ACTION_CANCEL:
                down = -1; activeSlider = null; dragging = false; invalidate();
                return true;
        }
        return true;
    }

    private boolean hitClose(float x, float y) {
        float m = 18 * u;
        return x >= rClose.left - m && x <= rClose.right + m && y >= rClose.top - m && y <= rClose.bottom + m;
    }
}
