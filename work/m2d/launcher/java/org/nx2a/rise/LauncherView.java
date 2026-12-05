package org.nx2a.rise;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BlendMode;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.RenderEffect;
import android.graphics.RenderNode;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.SystemClock;
import android.text.Layout;
import android.text.StaticLayout;
import android.text.TextPaint;
import android.text.TextUtils;
import android.view.DisplayCutout;
import android.view.HapticFeedbackConstants;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.util.ArrayList;
import java.util.List;
import java.util.Random;

/** The launcher's one view, drawn on the canvas at the display's rate: the game's key art moving slowly under embers, its logo, Tr.s("Toque para entrar", "Tap to start")
 *  (a tap anywhere but the buttons enters), two buttons in the corner (Novidades, Configurações) and their panels. */
final class LauncherView extends View {
    static final int GOLD = 0xFFD9B864, GOLD_DIM = 0xFF8C7647, INK = 0xFFF1E6CB, MUTED = 0xFFA79E8A, PANEL = 0xF00A0C11, RED = 0xFFD84040;   // RED: the selection red of the game's UI atlas (common_iam)
    final LauncherActivity act; final Model prefs; final GameAssets assets; final GameFiles files; final Drivers drivers; final EdenSave eden;
    private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
    private final TextPaint tp = new TextPaint(Paint.ANTI_ALIAS_FLAG);
    private final long t0 = SystemClock.uptimeMillis(); private long last;
    private boolean running = true, stopped;
    private Typeface fTitle = Typeface.create(Typeface.SERIF, Typeface.BOLD), fBody = Typeface.DEFAULT;
    private Bitmap keyart, logo, frame, common, glow;   // common: the game's common_iam atlas (buttons, the gold diamond frame)
    private float W, H, u, safeL, safeR;
    // panels: 0 none, 1 settings, 2 news; their opening, 0..1
    private int panel, tab; private float open; private long enterAt = -1, assetsAt = -1;
    // on-device conversion state & smooth progress bar
    private ConvertState convState; private float convFade, convVisualPm;
    private final RectF rConvBtn1 = new RectF(), rConvBtn2 = new RectF();
    private final RenderNode bg = Build.VERSION.SDK_INT >= 29 ? new RenderNode("bg") : null;
    private String toast; private long toastAt;
    private final Random rnd = new Random(7);
    private final float[][] ember = new float[64][7];   // x, y, vx, vy, size, life, phase
    // touch
    private int down = -1; private float dx, dy, scroll, scrollMax, dragY0, scroll0; private boolean dragging, sliding;
    private final RectF rNews = new RectF(), rSettings = new RectF(), rPanel = new RectF(), rClose = new RectF(), rBody = new RectF();
    private final RectF[] rTabs = {new RectF(), new RectF(), new RectF(), new RectF(), new RectF()};
    private final List<Row> rows = new ArrayList<>();
    private List<String[]> news;

    LauncherView(LauncherActivity a) {
        super(a);
        act = a; setKeepScreenOn(true); setFocusable(true); setFocusableInTouchMode(true);
        prefs = new Model(a.getExternalFilesDir(null), a.getFilesDir());
        assets = new GameAssets(a.getFilesDir()); files = new GameFiles(a, prefs); drivers = new Drivers(a.getFilesDir()); eden = new EdenSave(a.getExternalFilesDir(null));
        glow = glowSprite();
        for (float[] e : ember) spawn(e, true);
        loadAssets();
    }

    // ---------------- the game's look: from the cache, or made from the RomFS the first time ----------------
    private void loadAssets() {
        if (assets.cached()) { apply(); return; }
        if (!prefs.romfsReadyNow()) return;
        assetsAt = SystemClock.uptimeMillis();
        new Thread(() -> { boolean ok = assets.build(); post(() -> { apply(); if (!ok) toast("Parte da aparência do jogo não pôde ser lida do RomFS"); }); }, "launcher-assets").start();
    }
    private void apply() {
        assets.load();
        keyart = assets.keyart; logo = assets.logo; frame = assets.frame; common = assets.common;
        if (assets.title != null) fTitle = assets.title;
        if (assets.title != null) fBody = assets.title;   // the game's Latin face (font_eul.fslt: CAP-SkipLatin-B) for every text
        assetsAt = SystemClock.uptimeMillis(); invalidate();
    }
    private static Bitmap glowSprite() {
        Bitmap b = Bitmap.createBitmap(64, 64, Bitmap.Config.ARGB_8888); Canvas c = new Canvas(b); Paint q = new Paint(Paint.ANTI_ALIAS_FLAG);
        q.setShader(new RadialGradient(32, 32, 32, new int[]{0xFFFFE9B0, 0xC0FF9A3C, 0x40FF5A14, 0x00FF3000}, new float[]{0f, 0.18f, 0.45f, 1f}, Shader.TileMode.CLAMP));
        c.drawCircle(32, 32, 32, q); return b;
    }
    private void spawn(float[] e, boolean anywhere) {
        e[0] = rnd.nextFloat(); e[1] = anywhere ? rnd.nextFloat() : 1.05f + rnd.nextFloat() * 0.1f;
        e[2] = (rnd.nextFloat() - 0.5f) * 0.02f; e[3] = -(0.025f + rnd.nextFloat() * 0.05f);
        e[4] = 0.4f + rnd.nextFloat() * rnd.nextFloat() * 1.6f; e[5] = 0; e[6] = rnd.nextFloat() * 6.28f;
    }

    // ---------------- lifecycle (LauncherActivity) ----------------
    void pause() { running = false; }
    void resume() { if (!stopped) { running = true; last = 0; invalidate(); } }
    void stop() { stopped = true; running = false; }
    void enterFailed() { enterAt = -1; entered = false; toast(Tr.s("O jogo não pôde ser lido: confira a importação em Configurações", "The game could not be read: check the import in Settings")); invalidate(); }
    void enterVmapMissing() { enterAt = -1; entered = false; prefs.refresh(); openPanel(1); tab = 0; builtTab = -1; toast(Tr.s("O arquivo XCI/NSP foi movido ou apagado. Selecione-o novamente", "The XCI/NSP file was moved or deleted. Select it again")); invalidate(); }
    void back() { if (converting()) return; if (panel != 0) closePanel(); }
    boolean converting() {
        return convState != null && (ConvertState.RUNNING.equals(convState.status) || ConvertState.PAUSED.equals(convState.status) || ConvertState.ERROR.equals(convState.status));
    }
    void onConvertUpdate(ConvertState st, boolean romfsJustReady) {
        if (st == null || ConvertState.IDLE.equals(st.status)) {
            convState = null; convVisualPm = 0; builtTab = -1; invalidate(); return;
        }
        if (ConvertState.DONE.equals(st.status)) {
            convState = null; convVisualPm = 0;
            prefs.refresh();
            ConvertState.clear(prefs.ext);
            loadAssets();
            toast(st.detail != null && !st.detail.isEmpty() ? st.detail : Tr.s("Jogo pronto para jogar!", "Game ready to play!"));
            builtTab = -1; invalidate(); return;
        }
        boolean was = converting();
        convState = st;
        if (!was) { panel = 0; convVisualPm = st.overallPm; }
        if (romfsJustReady) { prefs.refresh(); loadAssets(); }
        invalidate();
    }
    boolean key(KeyEvent e) {
        if (e.getAction() != KeyEvent.ACTION_DOWN || enterAt >= 0 || converting()) return false;
        int k = e.getKeyCode();
        if (k == KeyEvent.KEYCODE_BUTTON_B || k == KeyEvent.KEYCODE_ESCAPE) { back(); return true; }
        if (panel == 0 && (k == KeyEvent.KEYCODE_BUTTON_A || k == KeyEvent.KEYCODE_BUTTON_START || k == KeyEvent.KEYCODE_ENTER || k == KeyEvent.KEYCODE_DPAD_CENTER)) { tryEnter(); return true; }
        if (panel == 0 && (k == KeyEvent.KEYCODE_BUTTON_SELECT || k == KeyEvent.KEYCODE_MENU)) { openPanel(1); return true; }
        return false;
    }
    void toast(String s) { toast = s; toastAt = SystemClock.uptimeMillis(); invalidate(); }

    @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
        W = w; H = h; u = h / 1080f;
        WindowInsets in = getRootWindowInsets(); DisplayCutout dc = in != null ? in.getDisplayCutout() : null;
        safeL = Math.max(64 * u, (dc != null ? dc.getSafeInsetLeft() : 0) + 28 * u); safeR = Math.max(64 * u, (dc != null ? dc.getSafeInsetRight() : 0) + 28 * u);
        float d = 104 * u, cx = W - safeR - d / 2 - 8 * u;
        rNews.set(cx - d / 2, 70 * u, cx + d / 2, 70 * u + d); rSettings.set(cx - d / 2, 250 * u, cx + d / 2, 250 * u + d);
        float pw = Math.min(W - safeL - safeR - 40 * u, 1560 * u), ph = 900 * u;
        rPanel.set((W - pw) / 2, (H - ph) / 2, (W + pw) / 2, (H + ph) / 2);
    }

    // ---------------- drawing ----------------
    @Override protected void onDraw(Canvas c) {
        long now = SystemClock.uptimeMillis(); float t = (now - t0) / 1000f, dt = last == 0 ? 0 : Math.min(0.05f, (now - last) / 1000f); last = now;
        boolean conv = converting();
        if (conv && panel != 0) panel = 0;
        open += (panel != 0 ? 1 : -1) * dt / 0.22f; open = Math.max(0, Math.min(1, open));
        convFade += (conv ? 1 : -1) * dt / 0.32f; convFade = Math.max(0, Math.min(1, convFade));
        if (convState != null) {
            float target = convState.overallPm;
            if (target < convVisualPm) convVisualPm = target;
            else convVisualPm += (target - convVisualPm) * Math.min(1f, dt * 7.5f);
        }
        boolean blur = bg != null && Build.VERSION.SDK_INT >= 31 && open > 0;
        if (blur) {
            bg.setPosition(0, 0, (int) W, (int) H); Canvas b = bg.beginRecording(); scene(b, t, dt); bg.endRecording();
            float r = 26 * u * ease(open); bg.setRenderEffect(r > 0.5f ? RenderEffect.createBlurEffect(r, r, Shader.TileMode.CLAMP) : null);
            c.drawRenderNode(bg);
        } else scene(c, t, dt);
        if (open > 0) { p.setShader(null); p.setColor(Color.argb((int) (150 * ease(open)), 0, 0, 0)); c.drawRect(0, 0, W, H, p); }
        if (open < 1) home(c, t, 1 - ease(open));
        if (convFade > 0.005f && convState != null) drawConversion(c, t, ease(convFade));
        if (open > 0) { if (lastPanel == 1) settings(c, t, ease(open)); else news(c, ease(open)); }
        if (toast != null) drawToast(c, now);
        if (enterAt >= 0) {
            float k = Math.min(1, (now - enterAt) / 450f); p.setShader(null); p.setColor(Color.argb((int) (255 * k), 0, 0, 0)); c.drawRect(0, 0, W, H, p);
            if (k >= 1 && !entered) { entered = true; post(act::enter); }
        }
        if (running) postInvalidateOnAnimation();
    }
    private boolean entered; private int lastPanel;
    private static float ease(float x) { return 1 - (1 - x) * (1 - x) * (1 - x); }

    /** key art (slow zoom and drift), its grade and vignette, embers */
    private void scene(Canvas c, float t, float dt) {
        c.drawColor(0xFF07080B);
        if (keyart != null) {
            float a = Math.min(1, (SystemClock.uptimeMillis() - assetsAt) / 900f);
            float s = Math.max(W / keyart.getWidth(), H / keyart.getHeight()) * (1.07f + 0.035f * (float) Math.sin(t * 6.2832f / 48f));
            float ox = (W - keyart.getWidth() * s) / 2 + (float) Math.sin(t * 6.2832f / 61f) * 0.012f * W, oy = (H - keyart.getHeight() * s) / 2 + (float) Math.cos(t * 6.2832f / 53f) * 0.01f * H;
            Matrix m = new Matrix(); m.setScale(s, s); m.postTranslate(ox, oy);
            p.setShader(null); p.setAlpha((int) (255 * a)); c.drawBitmap(keyart, m, p); p.setAlpha(255);
        } else {
            p.setShader(new RadialGradient(W * 0.5f, H * 0.62f, W * 0.62f, new int[]{0xFF3A2414, 0xFF140E0B, 0xFF050608}, new float[]{0, 0.55f, 1}, Shader.TileMode.CLAMP));
            c.drawRect(0, 0, W, H, p);
        }
        // grade: darker top and bottom for the text, a warm vignette at the edges
        p.setShader(new LinearGradient(0, 0, 0, H, new int[]{0xB0000000, 0x30000000, 0x18000000, 0x60000000, 0xE0000000}, new float[]{0, 0.22f, 0.5f, 0.72f, 1}, Shader.TileMode.CLAMP));
        c.drawRect(0, 0, W, H, p);
        p.setShader(new RadialGradient(W / 2, H / 2, W * 0.72f, new int[]{0x00000000, 0x00000000, 0x9A050302}, new float[]{0, 0.55f, 1}, Shader.TileMode.CLAMP));
        c.drawRect(0, 0, W, H, p); p.setShader(null);
        // embers rising from the bottom
        p.setBlendMode(BlendMode.PLUS);
        for (float[] e : ember) {
            e[5] += dt; e[0] += (e[2] + 0.006f * (float) Math.sin(t * 1.3f + e[6])) * dt; e[1] += e[3] * dt;
            if (e[1] < -0.05f || e[0] < -0.05f || e[0] > 1.05f) spawn(e, false);
            float fade = Math.min(1, e[5] / 1.5f) * Math.min(1, (e[1] + 0.05f) / 0.35f), fl = 0.65f + 0.35f * (float) Math.sin(t * 7 + e[6] * 3);
            float r = e[4] * 9 * u;
            p.setAlpha((int) (235 * fade * fl)); c.drawBitmap(glow, null, new RectF(e[0] * W - r, e[1] * H - r, e[0] * W + r, e[1] * H + r), p);
        }
        p.setBlendMode(null); p.setAlpha(255);
    }

    private void home(Canvas c, float t, float a) {
        // the logo stays visible during conversion, subtly lifted to frame the progress bar below
        float cf = ease(convFade);
        float la = Math.min(1, Math.max(0, ((SystemClock.uptimeMillis() - (assetsAt < 0 ? t0 : assetsAt)) / 1000f - 0.15f) / 1.2f)) * a;
        if (logo != null) {
            float h = 0.47f * H, w = h * logo.getWidth() / logo.getHeight(), s = 1.035f - 0.035f * ease(la), cy = (0.385f - 0.03f * cf) * H;
            RectF r = new RectF(W / 2 - w * s / 2, cy - h * s / 2, W / 2 + w * s / 2, cy + h * s / 2);
            p.setAlpha((int) (255 * la)); c.drawBitmap(logo, null, r, p); p.setAlpha(255);
        } else {
            float ty = (0.36f - 0.03f * cf) * H;
            tp.setTypeface(fTitle); tp.setTextAlign(Paint.Align.CENTER); tp.setColor(INK); tp.setAlpha((int) (255 * a));
            tp.setTextSize(92 * u); tp.setShadowLayer(18 * u, 0, 4 * u, 0xCC000000); c.drawText("MONSTER HUNTER", W / 2, ty, tp);
            tp.setTextSize(76 * u); tp.setColor(0xFF9FD6F2); tp.setAlpha((int) (255 * a)); c.drawText("RISE", W / 2, ty + 96 * u, tp);
            tp.clearShadowLayer();
        }
        // All other UI elements fade out completely while converting!
        float uiA = a * (1 - cf);
        if (uiA <= 0.005f) return;
        boolean ok = prefs.installed();
        String msg = ok ? Tr.s("Toque para entrar", "Tap to start") : Tr.s("Importe o seu jogo em Configurações", "Import your game in Settings");
        float y = 0.892f * H, pulse = ok ? 0.55f + 0.45f * (0.5f + 0.5f * (float) Math.cos(t * 6.2832f / 2.4f)) : 0.9f;
        tp.setTypeface(fTitle); tp.setTextAlign(Paint.Align.CENTER); tp.setTextSize(33 * u); tp.setColor(INK); tp.setShadowLayer(10 * u, 0, 2 * u, 0xE0000000);
        tp.setAlpha((int) (255 * uiA * pulse)); c.drawText(msg, W / 2, y, tp); tp.clearShadowLayer();
        float tw = tp.measureText(msg) / 2 + 26 * u, len = 220 * u, ly = y - 11 * u;
        for (int s = -1; s <= 1; s += 2) {
            float x0 = W / 2 + s * tw, x1 = x0 + s * len;
            p.setShader(new LinearGradient(x0, ly, x1, ly, Color.argb((int) (220 * uiA), 0xD9, 0xB8, 0x64), Color.argb(0, 0xD9, 0xB8, 0x64), Shader.TileMode.CLAMP));
            p.setStrokeWidth(2 * u); c.drawLine(x0, ly, x1, ly, p); p.setShader(null);
            p.setColor(GOLD); p.setAlpha((int) (255 * uiA)); diamondShape(c, x0 + s * 2 * u, ly, 6 * u, p, true);
            p.setAlpha((int) (140 * uiA)); diamondShape(c, x0 + s * (len * 0.55f), ly, 3 * u, p, true);
        }
        // top left: what is installed
        tp.setTypeface(fBody); tp.setTextAlign(Paint.Align.LEFT); tp.setTextSize(25 * u); tp.setShadowLayer(6 * u, 0, 1 * u, 0xC0000000);
        tp.setColor(INK); tp.setAlpha((int) (205 * uiA)); c.drawText(ok ? Tr.s("Versão do jogo: ", "Game version: ") + prefs.gameVersion() : Tr.s("Jogo não instalado", "Game not installed"), safeL, 66 * u, tp);
        tp.setColor(MUTED); tp.setAlpha((int) (205 * uiA)); c.drawText(Model.PORT, safeL, 102 * u, tp);
        tp.clearShadowLayer();
        // the corner's buttons
        cornerButton(c, rNews, Tr.s("Novidades", "News"), 0, uiA);
        cornerButton(c, rSettings, Tr.s("Configurações", "Settings"), 1, uiA);
    }

    /** Conversion progress bar in the launcher's own visual language (gold rule, diamonds, dark glass track, shimmer & ember tip) */
    private void drawConversion(Canvas c, float t, float a) {
        ConvertState st = convState;
        if (st == null) return;
        boolean paused = ConvertState.PAUSED.equals(st.status);
        boolean err = ConvertState.ERROR.equals(st.status);
        boolean live = ConvertState.RUNNING.equals(st.status);

        float bw = Math.min(W - safeL - safeR - 80 * u, 1340 * u);
        float x0 = (W - bw) / 2f, x1 = x0 + bw;
        float barH = 22 * u, barY = 0.785f * H;
        float frac = Math.max(0f, Math.min(1f, convVisualPm / 1000f));

        // Top row: stage title (left) + percentage (right)
        String title = st.stageTitle();
        if (paused) title += Tr.s(" · Pausado", " · Paused");
        else if (err) title += Tr.s(" · Interrompido", " · Interrupted");
        tp.setTypeface(fTitle); tp.setTextAlign(Paint.Align.LEFT); tp.setTextSize(31 * u);
        tp.setColor(err ? 0xFFF08A78 : INK); tp.setAlpha((int) (255 * a));
        tp.setShadowLayer(10 * u, 0, 2 * u, 0xE0000000);
        c.drawText(title, x0, barY - 22 * u, tp);

        String pct = String.format(Tr.num(), "%.1f%%", convVisualPm / 10f);
        tp.setTextAlign(Paint.Align.RIGHT); tp.setTextSize(35 * u); tp.setColor(err ? 0xFFF08A78 : GOLD); tp.setAlpha((int) (255 * a));
        c.drawText(pct, x1, barY - 20 * u, tp);
        tp.clearShadowLayer();

        // Track background + double gold border
        RectF tr = new RectF(x0, barY, x1, barY + barH);
        p.setShader(null); p.setStyle(Paint.Style.FILL);
        p.setColor(0xD6080A0F); p.setAlpha((int) (215 * a)); c.drawRect(tr, p);

        // Filled progress bar with warm gold gradient + animated shimmer
        float fw = bw * frac;
        if (fw > 1f) {
            RectF fr = new RectF(x0 + 3 * u, barY + 3 * u, Math.max(x0 + 4 * u, x0 + fw - 2 * u), barY + barH - 3 * u);
            int cEnd = err ? 0xFFE07060 : (paused ? 0xFFC5A863 : 0xFFFFEAB5);
            int cMid = err ? 0xFFC05040 : GOLD;
            int cStart = err ? 0xFF6B2820 : 0xFF7B5B24;
            p.setShader(new LinearGradient(x0, 0, x0 + Math.max(40 * u, fw), 0, new int[]{cStart, cMid, cEnd}, new float[]{0f, 0.72f, 1f}, Shader.TileMode.CLAMP));
            p.setAlpha((int) (255 * a)); c.drawRect(fr, p); p.setShader(null);

            if (live) {
                // Smooth animated shimmer sweeping across the filled bar
                float sw = 240 * u;
                float sx = x0 - sw + ((t * 0.45f) % 1f) * (fw + sw * 2);
                c.save(); c.clipRect(fr);
                p.setShader(new LinearGradient(sx, 0, sx + sw, 0, new int[]{0x00FFF4D0, 0x70FFF4D0, 0x00FFF4D0}, null, Shader.TileMode.CLAMP));
                p.setAlpha((int) (255 * a)); c.drawRect(sx, fr.top, sx + sw, fr.bottom, p); p.setShader(null);
                c.restore();
            }
        }

        // Subtle stage dividers at 35% (extract->patch) and 45% (patch->shaders)
        p.setColor(0xFF0A0C11); p.setAlpha((int) (170 * a)); p.setStrokeWidth(2 * u);
        for (float mark : new float[]{0.35f, 0.45f}) {
            float mx = x0 + bw * mark;
            c.drawLine(mx, barY + 2 * u, mx, barY + barH - 2 * u, p);
        }

        // Outer & inner gold rules
        p.setStyle(Paint.Style.STROKE);
        p.setColor(GOLD_DIM); p.setAlpha((int) (240 * a)); p.setStrokeWidth(2 * u); c.drawRect(tr, p);
        p.setColor(GOLD); p.setAlpha((int) (110 * a)); p.setStrokeWidth(1 * u); c.drawRect(x0 + 3 * u, barY + 3 * u, x1 - 3 * u, barY + barH - 3 * u, p);
        p.setStyle(Paint.Style.FILL);

        // Signature gold diamonds on both ends
        float cy = barY + barH / 2f;
        p.setColor(GOLD); p.setAlpha((int) (255 * a));
        diamondShape(c, x0, cy, 8.5f * u, p, true);
        diamondShape(c, x1, cy, 8.5f * u, p, true);

        // Glowing ember tip at progress frontier
        if (live && frac > 0.008f && frac < 0.998f) {
            float tipX = x0 + fw, gr = 24 * u;
            p.setBlendMode(BlendMode.PLUS); p.setAlpha((int) (210 * a));
            c.drawBitmap(glow, null, new RectF(tipX - gr, cy - gr, tipX + gr, cy + gr), p);
            p.setBlendMode(null); p.setAlpha(255);
        }

        // Bottom row: detail (left, ellipsized cleanly so it never collides with right controls) + background hint & discreet control button (right)
        float infoY = barY + barH + 38 * u;
        tp.setTypeface(fBody); tp.setTextAlign(Paint.Align.LEFT); tp.setTextSize(24 * u);
        tp.setColor(err ? 0xFFF0A898 : INK); tp.setAlpha((int) (225 * a));
        tp.setShadowLayer(6 * u, 0, 1 * u, 0xD0000000);
        String det = st.detail != null ? st.detail : "";
        float maxDetW = live ? Math.max(260 * u, bw - 620 * u) : bw;
        CharSequence detClip = TextUtils.ellipsize(det, tp, maxDetW, TextUtils.TruncateAt.END);
        c.drawText(detClip, 0, detClip.length(), x0, infoY, tp);

        if (live) {
            float btnW = 164 * u, btnH = 48 * u;
            rConvBtn1.set(x1 - btnW, barY + barH + 10 * u, x1, barY + barH + 10 * u + btnH);
            rConvBtn2.setEmpty();
            plate(c, rConvBtn1, down == 201, a * 0.9f);
            tp.setTextAlign(Paint.Align.CENTER); tp.setTextSize(22 * u); tp.setColor(GOLD); tp.setAlpha((int) (245 * a));
            c.drawText(Tr.s("Pausar", "Pause"), rConvBtn1.centerX(), rConvBtn1.centerY() + 8 * u, tp);

            tp.setTextAlign(Paint.Align.RIGHT); tp.setTextSize(21 * u); tp.setColor(MUTED); tp.setAlpha((int) (210 * a));
            c.drawText(Tr.s("Continua em segundo plano se você sair", "Continues in background if you leave"), rConvBtn1.left - 24 * u, infoY, tp);
        } else {
            float btnW = 240 * u, btnH = 54 * u, gap = 22 * u, by = barY + barH + 58 * u;
            rConvBtn1.set(W / 2f - btnW - gap / 2f, by, W / 2f - gap / 2f, by + btnH);
            rConvBtn2.set(W / 2f + gap / 2f, by, W / 2f + btnW + gap / 2f, by + btnH);
            plate(c, rConvBtn1, true, a);
            tp.setTextAlign(Paint.Align.CENTER); tp.setTextSize(24 * u); tp.setColor(0xFFFFF1D2); tp.setAlpha((int) (255 * a));
            c.drawText(err ? Tr.s("Tentar novamente", "Retry") : Tr.s("Continuar", "Resume"), rConvBtn1.centerX(), rConvBtn1.centerY() + 8 * u, tp);
            plate(c, rConvBtn2, down == 202, a);
            tp.setColor(MUTED); tp.setAlpha((int) (235 * a));
            c.drawText(Tr.s("Cancelar", "Cancel"), rConvBtn2.centerX(), rConvBtn2.centerY() + 8 * u, tp);
        }
        tp.clearShadowLayer();
    }
    private void cornerButton(Canvas c, RectF r, String label, int icon, float a) {
        boolean pressed = down == (icon == 0 ? 101 : 102);
        float s = pressed ? 0.93f : 1f, cx = r.centerX(), cy = r.centerY(), d = r.width() * s;
        if (common != null) { p.setAlpha((int) (240 * a)); c.drawBitmap(common, new Rect(2, 2, 67, 67), new RectF(cx - d * 0.66f, cy - d * 0.66f, cx + d * 0.66f, cy + d * 0.66f), p); p.setAlpha(255); }   // the game's gold diamond frame
        else { p.setColor(0xD0101216); p.setAlpha((int) (210 * a)); diamondShape(c, cx, cy, d / 2, p, true); p.setColor(GOLD_DIM); p.setAlpha((int) (255 * a)); p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(2 * u); diamondShape(c, cx, cy, d / 2, p, false); p.setStyle(Paint.Style.FILL); }
        p.setColor(pressed ? 0xFFFFF3D0 : 0xFFE9D7A6); p.setAlpha((int) (255 * a)); p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(3.2f * u); p.setStrokeCap(Paint.Cap.ROUND); p.setStrokeJoin(Paint.Join.ROUND);
        if (icon == 0) iconNews(c, cx, cy, 20 * u * s); else iconGear(c, cx, cy, 20 * u * s);
        p.setStyle(Paint.Style.FILL);
        tp.setTypeface(fBody); tp.setTextAlign(Paint.Align.CENTER); tp.setTextSize(23 * u); tp.setColor(INK); tp.setAlpha((int) (235 * a)); tp.setShadowLayer(6 * u, 0, 1 * u, 0xE0000000);
        c.drawText(label, cx, r.bottom + 34 * u, tp); tp.clearShadowLayer();
    }
    private void iconGear(Canvas c, float x, float y, float r) {
        Path g = new Path();
        for (int i = 0; i < 16; i++) { double a0 = i * Math.PI / 8; float rr = (i % 2 == 0) ? r : r * 0.74f;
            float px = x + rr * (float) Math.cos(a0 - Math.PI / 16), py = y + rr * (float) Math.sin(a0 - Math.PI / 16), qx = x + rr * (float) Math.cos(a0 + Math.PI / 16), qy = y + rr * (float) Math.sin(a0 + Math.PI / 16);
            if (i == 0) g.moveTo(px, py); else g.lineTo(px, py); g.lineTo(qx, qy); }
        g.close(); c.drawPath(g, p); c.drawCircle(x, y, r * 0.34f, p);
    }
    private void iconNews(Canvas c, float x, float y, float r) {   // a scroll
        RectF b = new RectF(x - r * 0.8f, y - r, x + r * 0.8f, y + r);
        c.drawRoundRect(b, r * 0.15f, r * 0.15f, p);
        for (int i = 0; i < 3; i++) { float ly = y - r * 0.45f + i * r * 0.45f; c.drawLine(x - r * 0.45f, ly, x + (i == 2 ? 0.1f : 0.45f) * r, ly, p); }
    }
    /** The game's button plate (common_iam: the left half at (42,258) dark, (70,258) gold, 26 x 39): the half, its mirror, and the plain body between */
    private void plate(Canvas c, RectF r, boolean sel, float a) {
        if (common == null) {   // (before the game's look is read: a plain plate)
            p.setColor(sel ? 0xFF705731 : 0xFF2F2F2F); p.setAlpha((int) (255 * a)); c.drawRect(r, p);
            p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(2 * u); p.setColor(sel ? GOLD : 0xFF656769); p.setAlpha((int) (255 * a)); c.drawRect(r, p); p.setStyle(Paint.Style.FILL); return;
        }
        int sx = sel ? 70 : 42, sy = 258; float k = r.height() / 39f, cw = Math.min(26 * k, r.width() / 2);
        Rect half = new Rect(sx, sy, sx + 26, sy + 39), body = new Rect(sx + 23, sy, sx + 25, sy + 39);
        p.setAlpha((int) (255 * a));
        if (r.width() > 2 * cw) c.drawBitmap(common, body, new RectF(r.left + cw - 1, r.top, r.right - cw + 1, r.bottom), p);
        c.drawBitmap(common, half, new RectF(r.left, r.top, r.left + cw, r.bottom), p);
        c.save(); c.scale(-1, 1, r.right - cw / 2, 0); c.drawBitmap(common, half, new RectF(r.right - cw, r.top, r.right, r.bottom), p); c.restore();
        p.setAlpha(255);
    }
    private static void diamondShape(Canvas c, float x, float y, float r, Paint q, boolean fill) {
        Path d = new Path(); d.moveTo(x, y - r); d.lineTo(x + r, y); d.lineTo(x, y + r); d.lineTo(x - r, y); d.close();
        Paint.Style st = q.getStyle(); if (fill) q.setStyle(Paint.Style.FILL); c.drawPath(d, q); q.setStyle(st);
    }

    /** a panel in the game's style: dark glass, a gold double rule and the game's own corner ornament (message_window_mr) */
    private void frame(Canvas c, RectF r, float a, String title) {
        p.setShader(null); p.setColor(PANEL); p.setAlpha((int) (Color.alpha(PANEL) * a)); c.drawRect(r, p);
        p.setShader(new LinearGradient(0, r.top, 0, r.top + 160 * u, 0x22D9B864, 0x00D9B864, Shader.TileMode.CLAMP)); p.setAlpha((int) (255 * a)); c.drawRect(r, p); p.setShader(null);
        p.setStyle(Paint.Style.STROKE); p.setColor(GOLD_DIM); p.setAlpha((int) (255 * a)); p.setStrokeWidth(2 * u);
        c.drawRect(r.left + 6 * u, r.top + 6 * u, r.right - 6 * u, r.bottom - 6 * u, p);
        p.setStrokeWidth(1.2f * u); p.setAlpha((int) (150 * a)); c.drawRect(r.left + 13 * u, r.top + 13 * u, r.right - 13 * u, r.bottom - 13 * u, p);
        p.setStyle(Paint.Style.FILL); p.setAlpha(255);
        if (frame != null) {   // the corner ornament: the atlas' lone corner piece (0,70)-(35,105), transparent inside, mirrored for the others
            Rect src = new Rect(0, 70, 35, 105); float k = 2.4f * u * 35;
            for (int i = 0; i < 4; i++) {
                c.save(); float x = (i & 1) == 0 ? r.left : r.right, y = (i & 2) == 0 ? r.top : r.bottom;
                c.translate(x, y); c.scale((i & 1) == 0 ? 1 : -1, (i & 2) == 0 ? 1 : -1);
                p.setAlpha((int) (255 * a)); c.drawBitmap(frame, src, new RectF(-3 * u, -3 * u, k - 3 * u, k - 3 * u), p); c.restore();
            }
            p.setAlpha(255);
        }
        tp.setTypeface(fTitle); tp.setTextAlign(Paint.Align.LEFT); tp.setTextSize(46 * u); tp.setColor(INK); tp.setAlpha((int) (255 * a));
        c.drawText(title, r.left + 70 * u, r.top + 92 * u, tp);
        p.setShader(new LinearGradient(r.left + 60 * u, 0, r.right - 60 * u, 0, new int[]{0x00D9B864, 0xC0D9B864, 0x00D9B864}, null, Shader.TileMode.CLAMP));
        p.setAlpha((int) (255 * a)); p.setStrokeWidth(1.5f * u); c.drawLine(r.left + 60 * u, r.top + 122 * u, r.right - 60 * u, r.top + 122 * u, p); p.setShader(null);
        float cx = r.right - 78 * u, cy = r.top + 76 * u; rClose.set(cx - 34 * u, cy - 34 * u, cx + 34 * u, cy + 34 * u);
        p.setColor(down == 103 ? 0xFFFFF3D0 : GOLD); p.setAlpha((int) (255 * a)); p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(2 * u); diamondShape(c, cx, cy, 30 * u, p, false);
        p.setStrokeWidth(3 * u); p.setStrokeCap(Paint.Cap.ROUND); float k = 10 * u; c.drawLine(cx - k, cy - k, cx + k, cy + k, p); c.drawLine(cx - k, cy + k, cx + k, cy - k, p); p.setStyle(Paint.Style.FILL);
    }
    private RectF slide(float a) { RectF r = new RectF(rPanel); r.offset(0, (1 - a) * 36 * u); return r; }

    static String[] tabs() { return new String[]{Tr.s("Jogo", "Game"), Tr.s("Gráficos", "Graphics"), Tr.s("Controles", "Controls"), Tr.s("Som", "Sound"), Tr.s("Sistema", "System")}; }
    private void settings(Canvas c, float t, float a) {
        RectF r = slide(a); frame(c, r, a, Tr.s("Configurações", "Settings"));
        float tx = r.left + 70 * u, ty = r.top + 196 * u;
        String[] TABS = tabs();
        for (int i = 0; i < TABS.length; i++) {
            RectF b = rTabs[i]; b.set(tx - 18 * u, ty + i * 92 * u - 50 * u, tx + 250 * u, ty + i * 92 * u + 26 * u);
            boolean sel = i == tab;
            if (sel) { p.setColor(0x26D9B864); p.setAlpha((int) (0x26 * a)); c.drawRect(b, p); brackets(c, b, a); }
            tp.setTypeface(fTitle); tp.setTextAlign(Paint.Align.LEFT); tp.setTextSize(34 * u); tp.setColor(sel ? GOLD : MUTED); tp.setAlpha((int) (255 * a));
            c.drawText(TABS[i], tx + 8 * u, ty + i * 92 * u, tp);
        }
        p.setColor(GOLD_DIM); p.setAlpha((int) (120 * a)); p.setStrokeWidth(1.2f * u); c.drawLine(tx + 280 * u, r.top + 150 * u, tx + 280 * u, r.bottom - 60 * u, p);
        rBody.set(tx + 320 * u, r.top + 140 * u, r.right - 70 * u, r.bottom - 34 * u);
        buildRows();
        c.save(); c.clipRect(rBody); float y = rBody.top - scroll, total = 0;
        for (Row w : rows) { w.top = y; w.draw(c, rBody.left, y, rBody.width(), a); y += w.h; total += w.h; }
        c.restore();
        scrollMax = Math.max(0, total - rBody.height()); scrollHint(c, a);
    }
    private void brackets(Canvas c, RectF b, float a) {   // the selection cursor: corner brackets in the game's red
        p.setColor(RED); p.setAlpha((int) (240 * a)); p.setStyle(Paint.Style.STROKE); p.setStrokeWidth(3 * u); float k = 16 * u;
        Path q = new Path();
        q.moveTo(b.left, b.top + k); q.lineTo(b.left, b.top); q.lineTo(b.left + k, b.top);
        q.moveTo(b.right - k, b.top); q.lineTo(b.right, b.top); q.lineTo(b.right, b.top + k);
        q.moveTo(b.right, b.bottom - k); q.lineTo(b.right, b.bottom); q.lineTo(b.right - k, b.bottom);
        q.moveTo(b.left + k, b.bottom); q.lineTo(b.left, b.bottom); q.lineTo(b.left, b.bottom - k);
        c.drawPath(q, p); p.setStyle(Paint.Style.FILL);
    }

    private void news(Canvas c, float a) {
        RectF r = slide(a); frame(c, r, a, Tr.s("Novidades", "News"));
        if (news == null) news = readNews();
        rBody.set(r.left + 70 * u, r.top + 150 * u, r.right - 70 * u, r.bottom - 50 * u);
        c.save(); c.clipRect(rBody); float y = rBody.top - scroll, total = 0; int w = (int) rBody.width();
        for (String[] n : news) {
            tp.setTypeface(fTitle); tp.setTextSize(34 * u); tp.setColor(GOLD); tp.setAlpha((int) (255 * a)); tp.setTextAlign(Paint.Align.LEFT);
            c.drawText(n[0], rBody.left, y + 34 * u, tp);
            tp.setTypeface(fBody); tp.setTextSize(26 * u); tp.setTextAlign(Paint.Align.LEFT); tp.setColor(INK); tp.setAlpha((int) (225 * a));
            StaticLayout l = StaticLayout.Builder.obtain(n[1], 0, n[1].length(), tp, w).setLineSpacing(8 * u, 1).build();
            c.save(); c.translate(rBody.left, y + 54 * u); l.draw(c); c.restore();
            float h = 54 * u + l.getHeight() + 40 * u; y += h; total += h;
        }
        c.restore();
        scrollMax = Math.max(0, total - rBody.height()); scrollHint(c, a);
    }
    /** more below or above: the panel's glass fading over the text's edge, and a thin gold bar on the right */
    private void scrollHint(Canvas c, float a) {
        if (scrollMax <= 0) return;
        float f = 56 * u;
        if (scroll < scrollMax) { p.setShader(new LinearGradient(0, rBody.bottom - f, 0, rBody.bottom, 0x000A0C11, 0xF20A0C11, Shader.TileMode.CLAMP)); p.setAlpha((int) (255 * a)); c.drawRect(rBody.left, rBody.bottom - f, rBody.right, rBody.bottom + 2 * u, p); }
        if (scroll > 0) { p.setShader(new LinearGradient(0, rBody.top, 0, rBody.top + f, 0xF20A0C11, 0x000A0C11, Shader.TileMode.CLAMP)); p.setAlpha((int) (255 * a)); c.drawRect(rBody.left, rBody.top - 2 * u, rBody.right, rBody.top + f, p); }
        p.setShader(null);
        float h = rBody.height(), bh = Math.max(60 * u, h * h / (h + scrollMax)), by = rBody.top + (h - bh) * scroll / scrollMax, bx = rBody.right + 30 * u;
        p.setColor(GOLD_DIM); p.setAlpha((int) (70 * a)); c.drawRoundRect(bx - 2 * u, rBody.top, bx + 2 * u, rBody.bottom, 2 * u, 2 * u, p);
        p.setColor(GOLD); p.setAlpha((int) (200 * a)); c.drawRoundRect(bx - 2 * u, by, bx + 2 * u, by + bh, 2 * u, 2 * u, p);
    }
    private List<String[]> readNews() {
        List<String[]> out = new ArrayList<>(); String title = null; StringBuilder body = new StringBuilder();
        try (BufferedReader rd = new BufferedReader(new InputStreamReader(act.getAssets().open(Tr.en ? "launcher/news_en.txt" : "launcher/news.txt"), "UTF-8"))) {
            for (String l; (l = rd.readLine()) != null; ) {
                if (l.startsWith("# ")) { if (title != null) out.add(new String[]{title, body.toString().trim()}); title = l.substring(2); body.setLength(0); }
                else body.append(l).append('\n');
            }
        } catch (Exception e) { out.add(new String[]{Tr.s("Novidades", "News"), Tr.s("Nada por aqui ainda.", "Nothing here yet.")}); return out; }
        if (title != null) out.add(new String[]{title, body.toString().trim()});
        return out;
    }

    private void drawToast(Canvas c, long now) {
        float k = (now - toastAt) / 1000f; if (k > 3.2f) { toast = null; return; }
        float a = Math.min(1, Math.min(k / 0.2f, (3.2f - k) / 0.4f));
        tp.setTypeface(fBody); tp.setTextSize(27 * u); tp.setTextAlign(Paint.Align.CENTER);
        float w = tp.measureText(toast) + 80 * u, y = H - 120 * u; RectF r = new RectF(W / 2 - w / 2, y - 46 * u, W / 2 + w / 2, y + 22 * u);
        p.setColor(0xE60A0C11); p.setAlpha((int) (230 * a)); c.drawRoundRect(r, 6 * u, 6 * u, p);
        p.setStyle(Paint.Style.STROKE); p.setColor(GOLD_DIM); p.setAlpha((int) (255 * a)); p.setStrokeWidth(1.5f * u); c.drawRoundRect(r, 6 * u, 6 * u, p); p.setStyle(Paint.Style.FILL);
        tp.setColor(INK); tp.setAlpha((int) (255 * a)); c.drawText(toast, W / 2, y - 2 * u, tp);
    }

    // ---------------- the settings' rows ----------------
    abstract class Row {
        String label, desc; float h = 104 * u, top; boolean tall;   // tall: a paragraph under the label (Info)
        Row(String l, String d) { label = l; desc = d; }
        void draw(Canvas c, float x, float y, float w, float a) {
            boolean plain = desc == null && !tall; if (plain) h = 104 * u;
            tp.setTypeface(fBody); tp.setTextAlign(Paint.Align.LEFT); tp.setTextSize(30 * u); tp.setColor(enabled() ? INK : MUTED); tp.setAlpha((int) (255 * a));
            c.drawText(label, x, y + (plain ? 62 : 46) * u, tp);
            if (desc != null) {   // up to two lines, as wide as the control leaves
                tp.setTextSize(22 * u); tp.setColor(MUTED); tp.setAlpha((int) (230 * a));
                StaticLayout l = StaticLayout.Builder.obtain(desc, 0, desc.length(), tp, (int) Math.max(200 * u, w - controlWidth() - 48 * u))
                        .setMaxLines(2).setEllipsize(TextUtils.TruncateAt.END).setLineSpacing(3 * u, 1).build();
                c.save(); c.translate(x, y + 61 * u); l.draw(c); c.restore();
                h = Math.max(118 * u, 61 * u + l.getHeight() + 26 * u);
            }
            p.setColor(GOLD_DIM); p.setAlpha((int) (60 * a)); p.setStrokeWidth(1 * u); c.drawLine(x, y + h - 2 * u, x + w, y + h - 2 * u, p);
            control(c, x + w, y + (plain ? 52 : 58) * u, a);
        }
        boolean enabled() { return true; }
        float controlWidth() { return 0; }
        abstract void control(Canvas c, float right, float cy, float a);
        abstract boolean tap(float x, float y);
        void drag(float x) { }
    }
    /** options as gold pills, the chosen one filled */
    class Choice extends Row {
        final String[] opts; final java.util.function.IntSupplier get; final java.util.function.IntConsumer set; final java.util.function.BooleanSupplier on;
        final RectF[] hit;
        Choice(String l, String d, String[] o, java.util.function.IntSupplier g, java.util.function.IntConsumer s, java.util.function.BooleanSupplier on) {
            super(l, d); opts = o; get = g; set = s; this.on = on; hit = new RectF[o.length]; for (int i = 0; i < o.length; i++) hit[i] = new RectF(); }
        @Override boolean enabled() { return on == null || on.getAsBoolean(); }
        @Override float controlWidth() { tp.setTypeface(fBody); tp.setTextSize(25 * u); float w = 0; for (String o : opts) w += Math.max(150 * u, tp.measureText(o) + 76 * u) + 12 * u; return w; }
        @Override void control(Canvas c, float right, float cy, float a) {
            tp.setTypeface(fBody); tp.setTextSize(25 * u); tp.setTextAlign(Paint.Align.CENTER);
            float x = right; int sel = get.getAsInt(); boolean en = enabled();
            for (int i = opts.length - 1; i >= 0; i--) {
                float w = Math.max(150 * u, tp.measureText(opts[i]) + 76 * u); RectF b = hit[i]; b.set(x - w, cy - 31 * u, x, cy + 31 * u); x -= w + 12 * u;
                boolean s = i == sel;
                plate(c, b, s, a * (en ? 1 : 0.5f));
                tp.setColor(s ? 0xFFFFF1D2 : en ? 0xFFB9B2A2 : MUTED); tp.setAlpha((int) ((en ? 255 : 150) * a)); tp.setShadowLayer(3 * u, 0, 1 * u, 0xC0000000);
                c.drawText(opts[i], b.centerX(), cy + 9 * u, tp); tp.clearShadowLayer();
            }
        }
        @Override boolean tap(float x, float y) { if (!enabled()) return false; for (int i = 0; i < hit.length; i++) if (hit[i].contains(x, y) && i != get.getAsInt()) { set.accept(i); return true; } return false; }
    }
    class Slider extends Row {
        final int min, max, step;
        final java.util.function.IntSupplier get; final java.util.function.IntConsumer set; final RectF track = new RectF();
        Slider(String l, String d, java.util.function.IntSupplier g, java.util.function.IntConsumer s) { this(l, d, 0, 100, 5, g, s); }
        Slider(String l, String d, int min, int max, int step, java.util.function.IntSupplier g, java.util.function.IntConsumer s) {
            super(l, d); this.min = min; this.max = max; this.step = step; get = g; set = s;
        }
        @Override float controlWidth() { return 560 * u; }
        @Override void control(Canvas c, float right, float cy, float a) {
            float w = 420 * u; track.set(right - w - 130 * u, cy - 30 * u, right - 130 * u, cy + 30 * u);
            int val = Math.max(min, Math.min(max, get.getAsInt()));
            float k = (val - min) / (float) Math.max(1, max - min), kx = track.left + k * track.width();
            p.setColor(0x50000000); p.setAlpha((int) (140 * a)); c.drawRoundRect(track.left, cy - 4 * u, track.right, cy + 4 * u, 4 * u, 4 * u, p);
            p.setColor(GOLD); p.setAlpha((int) (255 * a)); c.drawRoundRect(track.left, cy - 4 * u, kx, cy + 4 * u, 4 * u, 4 * u, p);
            diamondShape(c, kx, cy, 15 * u, p, true);
            tp.setTypeface(fBody); tp.setTextSize(26 * u); tp.setTextAlign(Paint.Align.RIGHT); tp.setColor(INK); tp.setAlpha((int) (255 * a));
            c.drawText(val + "%", right, cy + 9 * u, tp);
        }
        @Override boolean tap(float x, float y) { if (!track.contains(x, y)) return false; drag(x); return true; }
        @Override void drag(float x) {
            float k = Math.max(0, Math.min(1, (x - track.left) / track.width()));
            int v = min + Math.round(k * (max - min) / step) * step;
            v = Math.max(min, Math.min(max, v));
            if (v != get.getAsInt()) set.accept(v);
        }
    }
    class Button extends Row {
        final java.util.function.Supplier<String> text; final Runnable go; final java.util.function.BooleanSupplier on; final RectF b = new RectF();
        Button(String l, String d, java.util.function.Supplier<String> t, Runnable g, java.util.function.BooleanSupplier on) { super(l, d); text = t; go = g; this.on = on; }
        @Override boolean enabled() { return on == null || on.getAsBoolean(); }
        @Override float controlWidth() { String s = text.get(); if (s == null) return 0; tp.setTypeface(fBody); tp.setTextSize(25 * u); return Math.max(170 * u, tp.measureText(s) + 84 * u); }
        @Override void control(Canvas c, float right, float cy, float a) {
            String s = text.get(); if (s == null) return;
            tp.setTypeface(fBody); tp.setTextSize(25 * u); tp.setTextAlign(Paint.Align.CENTER);
            float w = Math.max(170 * u, tp.measureText(s) + 84 * u); b.set(right - w, cy - 31 * u, right, cy + 31 * u); boolean en = enabled();
            plate(c, b, false, a * (en ? 1 : 0.5f));
            tp.setColor(en ? GOLD : MUTED); tp.setAlpha((int) ((en ? 255 : 150) * a)); tp.setShadowLayer(3 * u, 0, 1 * u, 0xC0000000); c.drawText(s, b.centerX(), cy + 9 * u, tp); tp.clearShadowLayer();
        }
        @Override boolean tap(float x, float y) { if (!enabled() || go == null || !b.contains(x, y)) return false; go.run(); return true; }
    }
    /** a value on the right, and lines under the label when it says more */
    class Info extends Row {
        final java.util.function.Supplier<String> value;
        Info(String l, java.util.function.Supplier<String> d, java.util.function.Supplier<String> v, boolean full) { super(l, null); value = v; this.d = d; this.full = full; }
        final java.util.function.Supplier<String> d; final boolean full;   // full: the paragraph as wide as the row
        @Override void draw(Canvas c, float x, float y, float w, float a) {
            desc = null; String more = d == null ? null : d.get();
            StaticLayout l = null;
            if (more != null) { tp.setTypeface(fBody); tp.setTextSize(22 * u); l = StaticLayout.Builder.obtain(more, 0, more.length(), tp, (int) (full ? w : w - 320 * u)).setLineSpacing(5 * u, 1).build(); }
            tall = l != null; h = Math.max(118 * u, 70 * u + (l != null ? l.getHeight() : 0) + 26 * u);
            super.draw(c, x, y, w, a);
            if (l != null) { tp.setTypeface(fBody); tp.setTextSize(22 * u); tp.setTextAlign(Paint.Align.LEFT); tp.setColor(MUTED); tp.setAlpha((int) (230 * a)); c.save(); c.translate(x, y + 62 * u); l.draw(c); c.restore(); }
        }
        @Override void control(Canvas c, float right, float cy, float a) {
            String v = value == null ? null : value.get(); if (v == null) return;
            tp.setTypeface(fBody); tp.setTextSize(25 * u); tp.setTextAlign(Paint.Align.RIGHT); tp.setColor(GOLD); tp.setAlpha((int) (255 * a)); c.drawText(v, right, full ? cy - 12 * u : cy + 9 * u, tp);   // (full: on the label's line, above the paragraph)
        }
        @Override boolean tap(float x, float y) { return false; }
    }

    private int builtTab = -1;
    private void buildRows() {
        if (builtTab == tab) return; builtTab = tab; rows.clear(); scroll = 0;
        final Model m = prefs;
        if (tab == 0) {
            rows.add(new Info(Tr.s("Jogo instalado", "Installed game"), m::installedDetail, () -> m.installed() ? Tr.s("Pronto para jogar", "Ready to play") : Tr.s("Não instalado", "Not installed"), false));
            rows.add(new Button(Tr.s("Chaves do console (prod.keys)", "Console keys (prod.keys)"), null, () -> m.keysPresent() ? Tr.s("Trocar", "Replace") : Tr.s("Importar", "Import"), () -> act.pick(LauncherActivity.PICK_KEYS), null));
            rows.add(new Button(Tr.s("Arquivos do jogo (XCI / NSP)", "Game files (XCI / NSP)"), null, () -> m.installed() && m.romfsReadyNow() ? Tr.s("Instalado", "Installed") : Tr.s("Selecionar", "Select"), () -> act.pick(LauncherActivity.PICK_GAME), () -> m.keysPresent() && !(m.installed() && m.romfsReadyNow())) {
                @Override void draw(Canvas c, float x, float y, float w, float a) { desc = m.installed() && m.romfsReadyNow() ? null : files.summary(); super.draw(c, x, y, w, a); } });
            rows.add(new Button(Tr.s("Save (.zip)", "Save (.zip)"), null, () -> eden.staged != null ? Tr.s("Aplicar", "Apply") : Tr.s("Importar", "Import"),
                    () -> { if (eden.staged != null) { toast(eden.apply()); builtTab = -1; } else act.pick(LauncherActivity.PICK_SAVE); }, null) {
                @Override void draw(Canvas c, float x, float y, float w, float a) { desc = eden.info; super.draw(c, x, y, w, a); } });
        } else if (tab == 1) {
            rows.add(new Choice(Tr.s("Resolução", "Resolution"), null, new String[]{"720p", "1080p"}, () -> m.docked() ? 1 : 0, v -> m.setDocked(v == 1), null));
            rows.add(new Choice(Tr.s("Geração de quadros", "Frame generation"), null, new String[]{Tr.s("Desligada", "Off"), Tr.s("Ligada", "On")}, () -> m.framegen() ? 1 : 0, v -> m.setFramegen(v == 1), null));
            rows.add(new Choice(Tr.s("Quadros por segundo", "Frames per second"), null, new String[]{"30", "60"}, () -> m.rate() == 60 ? 1 : 0, v -> m.setRate(v == 1 ? 60 : 30), () -> !m.framegen()));
            rows.add(new Choice(Tr.s("Baixa latência", "Low latency"), null, new String[]{Tr.s("Desligada", "Off"), Tr.s("Ligada", "On")}, () -> m.lowlat() ? 1 : 0, v -> m.setLowlat(v == 1), null));
            rows.add(new Choice(Tr.s("Driver Vulkan", "Vulkan driver"), null, new String[]{Tr.s("Do app", "Built-in"), Tr.s("Próprio", "Custom")}, () -> drivers.active() ? 1 : 0,
                    v -> { if (!drivers.setActive(v == 1)) toast(Tr.s("Não foi possível trocar o driver", "Could not switch the driver")); else toast(v == 1 ? Tr.s("O jogo usa o seu driver ao entrar", "The game will use your driver") : Tr.s("O jogo usa o Turnip do app", "The game will use the built-in Turnip")); }, drivers::imported) {
                @Override void draw(Canvas c, float x, float y, float w, float a) {
                    String last = drivers.active() ? Drivers.lastRun(prefs.ext) : null;
                    desc = drivers.active() ? drivers.label() + (last != null ? " · " + last : "") : null; super.draw(c, x, y, w, a); } });
            rows.add(new Button(Tr.s("Turnip próprio (.zip)", "Custom Turnip (.zip)"), null, () -> drivers.imported() ? Tr.s("Trocar", "Replace") : Tr.s("Importar", "Import"), () -> act.pick(LauncherActivity.PICK_DRIVER), null));
            rows.add(new Choice(Tr.s("Mostrar FPS", "Show FPS"), null, new String[]{Tr.s("Não", "No"), Tr.s("Sim", "Yes")}, () -> m.fps() ? 1 : 0, v -> m.setFps(v == 1), null));
            rows.add(new Choice(Tr.s("Oclusão de ambiente (AO)", "Ambient occlusion (AO)"), Tr.s("Sombras de contato no chão e objetos", "Contact shading on ground and geometry"), new String[]{Tr.s("Desligada", "Off"), Tr.s("Ligada", "On")}, () -> m.reAo() ? 1 : 0, v -> m.setReAo(v == 1), null));
            rows.add(new Choice(Tr.s("Sombras dinâmicas", "Dynamic shadows"), Tr.s("Sombras de caçadores e monstros em movimento", "Shadows cast by moving characters and monsters"), new String[]{Tr.s("Desligadas", "Off"), Tr.s("Ligadas", "On")}, () -> m.reDynShadow() ? 1 : 0, v -> m.setReDynShadow(v == 1), null));
            rows.add(new Choice(Tr.s("Movimento da folhagem", "Foliage sway"), null, new String[]{Tr.s("Desligado", "Off"), Tr.s("Ligado", "On")}, () -> m.reSway() ? 1 : 0, v -> m.setReSway(v == 1), null));
            rows.add(new Choice(Tr.s("Distância de objetos", "Object draw distance"), null, new String[]{"75%", "100%"}, () -> m.reDrawDist() >= 90 ? 1 : 0, v -> m.setReDrawDist(v == 1 ? 100 : 75), null));
            rows.add(new Choice(Tr.s("Detalhe dos modelos", "Model detail"), null, new String[]{Tr.s("Baixo", "Low"), Tr.s("Padrão", "Standard")}, () -> m.reLod() >= 90 ? 1 : 0, v -> m.setReLod(v == 1 ? 100 : 75), null));
            rows.add(new Choice(Tr.s("Efeitos e partículas", "Effects & particles"), null, new String[]{Tr.s("Reduzido", "Reduced"), Tr.s("Padrão", "Standard")}, () -> m.reEffects() == 0 ? 1 : 0, v -> m.setReEffects(v == 1 ? 0 : 1), null));
        } else if (tab == 2) {
            android.content.SharedPreferences tp = act.getSharedPreferences(TouchOverlay.PREFS_NAME, Context.MODE_PRIVATE);
            String prefix = "touch." + tp.getInt("touchProfile", 0) + ".";
            rows.add(new Choice(Tr.s("Controles na tela", "On-screen controls"), null, new String[]{Tr.s("Desligados", "Off"), Tr.s("Ligados", "On")}, () -> m.overlay() ? 1 : 0, v -> m.setOverlay(v == 1), null));
            rows.add(new Choice(Tr.s("Layout dos botões", "Button layout"), null, new String[]{"Switch", "Xbox"}, () -> tp.getBoolean("xbox", false) ? 1 : 0, v -> tp.edit().putBoolean("xbox", v == 1).apply(), null));
            rows.add(new Choice(Tr.s("Perfil de toque", "Touch profile"), null, new String[]{Tr.s("Padrão", "Default"), Tr.s("Compacto", "Compact"), Tr.s("Personalizado", "Custom")}, () -> tp.getInt("touchProfile", 0), v -> { tp.edit().putInt("touchProfile", v).apply(); builtTab = -1; }, null));
            rows.add(new Slider(Tr.s("Tamanho dos controles", "Control size"), null, 70, 150, 5, () -> tp.getInt(prefix + "size", 100), v -> tp.edit().putInt(prefix + "size", v).apply()));
            rows.add(new Slider(Tr.s("Opacidade", "Opacity"), null, 20, 90, 5, () -> tp.getInt(prefix + "opacity", 60), v -> tp.edit().putInt(prefix + "opacity", v).apply()));
            rows.add(new Slider(Tr.s("Sensibilidade de movimentação", "Movement sensitivity"), null, 25, 200, 5, () -> tp.getInt(prefix + "moveSensitivity", 100), v -> tp.edit().putInt(prefix + "moveSensitivity", v).apply()));
            rows.add(new Slider(Tr.s("Sensibilidade da câmera", "Camera sensitivity"), null, 25, 200, 5, () -> tp.getInt(prefix + "cameraSensitivity", 100), v -> tp.edit().putInt(prefix + "cameraSensitivity", v).apply()));
            rows.add(new Button(Tr.s("Tamanho por botão", "Per-button size"), null, () -> Tr.s("Ajustar", "Adjust"), () -> TouchOverlay.showSizes(act, tp, null), null));
            rows.add(new Button(Tr.s("Restaurar disposição padrão", "Reset default layout"), null, () -> Tr.s("Restaurar", "Reset"), () -> { TouchOverlay.resetCurrentProfile(tp); toast(Tr.s("Disposição padrão restaurada", "Default layout restored")); }, null));
        } else if (tab == 3) {
            rows.add(new Slider(Tr.s("Volume do jogo", "Game volume"), null, m::volume, v -> { m.setVolume(v); LauncherActivity.nativeVolume(v); }));
            rows.add(new Choice(Tr.s("Vibração", "Vibration"), null, new String[]{Tr.s("Desligada", "Off"), Tr.s("Ligada", "On")}, () -> m.rumble() ? 1 : 0, v -> m.setRumble(v == 1), null));
        } else {
            rows.add(new Choice("Idioma / Language", null, new String[]{"Português", "English"}, () -> Tr.en ? 1 : 0, v -> { m.setLang(v == 1 ? "en" : "pt"); news = null; builtTab = -1; }, null));
            rows.add(new Choice(Tr.s("Fixar o app durante o jogo", "Pin the app while playing"), null, new String[]{Tr.s("Não", "No"), Tr.s("Sim", "Yes")}, () -> m.pin() ? 1 : 0, v -> m.setPin(v == 1), null));
            rows.add(new Info(Tr.s("Sobre", "About"), () -> Tr.s("Port não oficial, feito por fãs, sem ligação com a Capcom ou a Nintendo. Só funciona com a cópia do próprio jogador e com as chaves do console dele: nada do jogo vem com o app, e a arte, o logo, as fontes e as molduras que aparecem aqui são lidos dessa cópia.\n\nMonster Hunter Rise e Monster Hunter Rise: Sunbreak © CAPCOM CO., LTD. Monster Hunter, CAPCOM e RE ENGINE são marcas da Capcom. Fontes do jogo: Capcom e Fontworks (Rodin NTLG). Nintendo Switch é marca da Nintendo.\n\nCódigo aberto usado: nxnative (seedds), licença MIT, e o port Android dele, nx2android (shirai91), na mesma árvore e sob a mesma licença · Mesa Turnip, MIT, build Gen8 V39 de StevenMXZ · libadrenotools (Billy Laws), BSD-2-Clause · Zstandard (Meta), BSD · libvpx (WebM Project), BSD · stb_vorbis (Sean Barrett), domínio público · bcdec (Sergii Kudlai), MIT · Ryujinx (tradutor de shaders, Spv.Generator), MIT · LibHac (Alex Barney), MIT · ZstdSharp (Oleg Stepanischev), MIT · runtime .NET, Humanizer e RecyclableMemoryStream (.NET Foundation, Microsoft), MIT · Gommon (GreemDev), MIT · MsgPack.Cli (FUJIWARA Yusuke), Apache 2.0 · Python 3.14 (PSF), licença PSF · Capstone (Nguyen Anh Quynh), BSD-3-Clause · OpenSSL 3, Apache 2.0. Os textos completos estão em Licenças de terceiros, logo abaixo.\n\nPesquisa de formatos: REE.PAK.Tool (Ekey), MHR Tex Chopper (AsteriskAmpersand) e deko3d (fincs).", "Unofficial fan port, not affiliated with Capcom or Nintendo. It only runs with the player's own copy of the game and their own console's keys: nothing of the game comes with the app, and the art, logo, fonts and frames shown here are read from that copy.\n\nMonster Hunter Rise and Monster Hunter Rise: Sunbreak © CAPCOM CO., LTD. Monster Hunter, CAPCOM and RE ENGINE are trademarks of Capcom. Game fonts: Capcom and Fontworks (Rodin NTLG). Nintendo Switch is a trademark of Nintendo.\n\nOpen source used: nxnative (seedds), MIT license, and its Android port nx2android (shirai91), in the same tree under the same license · Mesa Turnip, MIT, Gen8 V39 build by StevenMXZ · libadrenotools (Billy Laws), BSD-2-Clause · Zstandard (Meta), BSD · libvpx (WebM Project), BSD · stb_vorbis (Sean Barrett), public domain · bcdec (Sergii Kudlai), MIT · Ryujinx (shader translator, Spv.Generator), MIT · LibHac (Alex Barney), MIT · ZstdSharp (Oleg Stepanischev), MIT · .NET runtime, Humanizer and RecyclableMemoryStream (.NET Foundation, Microsoft), MIT · Gommon (GreemDev), MIT · MsgPack.Cli (FUJIWARA Yusuke), Apache 2.0 · Python 3.14 (PSF), PSF license · Capstone (Nguyen Anh Quynh), BSD-3-Clause · OpenSSL 3, Apache 2.0. The full texts are in Third-party licenses, just below.\n\nFormat research: REE.PAK.Tool (Ekey), MHR Tex Chopper (AsteriskAmpersand) and deko3d (fincs)."), () -> Model.PORT, true));
            rows.add(new Button(Tr.s("Licenças de terceiros", "Third-party licenses"), null, () -> Tr.s("Ver", "View"), act::showLicenses, null));
        }
    }

    // ---------------- touch ----------------
    private void openPanel(int which) { panel = which; lastPanel = which; scroll = 0; builtTab = -1; if (which == 1 && tab < 0) tab = 0; haptic(); invalidate(); }
    private void closePanel() { panel = 0; haptic(); invalidate(); }
    private void haptic() { if (prefs.rumble()) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY); }
    private void tryEnter() {
        if (!prefs.installed()) { openPanel(1); tab = 0; builtTab = -1; toast(Tr.s("Primeiro importe a sua cópia do jogo", "Import your copy of the game first")); return; }
        if (enterAt >= 0) return;
        haptic(); enterAt = SystemClock.uptimeMillis(); invalidate();
    }
    @Override public boolean onTouchEvent(MotionEvent e) {
        if (enterAt >= 0 || open > 0 && open < 1 && panel == 0) return true;
        float x = e.getX(), y = e.getY();
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                dx = x; dy = y; dragging = sliding = false; dragY0 = y; scroll0 = scroll; down = -1;
                if (converting()) {
                    if (rConvBtn1.contains(x, y)) down = 201;
                    else if (!rConvBtn2.isEmpty() && rConvBtn2.contains(x, y)) down = 202;
                } else if (panel == 0) { if (hit(rNews, x, y)) down = 101; else if (hit(rSettings, x, y)) down = 102; }
                else if (hit(rClose, x, y)) down = 103;
                else if (panel == 1) for (Row w : rows) if (w instanceof Slider && ((Slider) w).track.contains(x, y)) { sliding = true; w.drag(x); }
                invalidate(); return true;
            case MotionEvent.ACTION_MOVE:
                if (converting()) return true;
                if (sliding) { for (Row w : rows) if (w instanceof Slider) w.drag(x); invalidate(); return true; }
                if (panel != 0 && (dragging || Math.abs(y - dy) > 18 * u)) { dragging = true; scroll = Math.max(0, Math.min(scrollMax, scroll0 - (y - dragY0))); invalidate(); }
                return true;
            case MotionEvent.ACTION_UP:
                int d = down; down = -1; invalidate();
                if (converting()) {
                    if (d == 201 && rConvBtn1.contains(x, y)) {
                        haptic();
                        if (ConvertState.RUNNING.equals(convState.status)) ConvertService.pause(act);
                        else { act.requestNotifPermission(); ConvertService.resume(act); }
                    } else if (d == 202 && !rConvBtn2.isEmpty() && rConvBtn2.contains(x, y)) {
                        haptic(); ConvertService.cancel(act);
                        convState = null; convVisualPm = 0; builtTab = -1;
                    }
                    return true;
                }
                if (sliding) { sliding = false; haptic(); return true; }
                if (dragging) return true;
                if (panel == 0) {
                    if (d == 101 && hit(rNews, x, y)) openPanel(2); else if (d == 102 && hit(rSettings, x, y)) { tab = Math.max(0, tab); openPanel(1); }
                    else if (d < 0) tryEnter();
                    return true;
                }
                if (d == 103 && hit(rClose, x, y)) { closePanel(); return true; }
                RectF pr = slide(1);
                if (!pr.contains(x, y)) { closePanel(); return true; }
                if (panel == 1) {
                    for (int i = 0; i < rTabs.length; i++) if (rTabs[i].contains(x, y) && tab != i) { tab = i; builtTab = -1; haptic(); return true; }
                    if (rBody.contains(x, y)) for (Row w : rows) if (w.tap(x, y)) { haptic(); return true; }
                }
                return true;
            case MotionEvent.ACTION_CANCEL: down = -1; sliding = dragging = false; invalidate(); return true;
        }
        return true;
    }
    private boolean hit(RectF r, float x, float y) { float m = 24 * u; return x > r.left - m && x < r.right + m && y > r.top - m && y < r.bottom + 50 * u; }

    // ---------------- the import (GameFiles) ----------------
    void savePicked(Uri uri) {
        toast(Tr.s("Lendo o save…", "Reading the save…"));
        new Thread(() -> { String r = eden.stage(act, uri); post(() -> { toast(r); builtTab = -1; invalidate(); }); }, "launcher-save").start();
    }
    void driverPicked(Uri uri) {
        toast(Tr.s("Lendo o pacote…", "Reading the package…"));
        new Thread(() -> { String r = drivers.importZip(act, uri); post(() -> { toast(r); builtTab = -1; invalidate(); }); }, "launcher-driver").start();
    }
    void keysPicked(Uri uri) { String r = files.importKeys(uri); toast(r); builtTab = -1; invalidate(); }
    void gamePicked(List<Uri> uris) {
        if (prefs.installed() && prefs.romfsReadyNow()) return;
        // If only the persisted XCI/NSP URI broke (file was moved), try relinking vmap without reconverting shaders
        if (prefs.installed() && !prefs.hasDiskRomfs() && prefs.hasVmap() && !prefs.romfsReadyNow()) {
            List<String> strUris = new ArrayList<>();
            for (Uri u : uris) strUris.add(u.toString());
            prefs.writeVmapSourceUris(strUris);
            if (LauncherActivity.mountVmapIfNeeded(act) && prefs.romfsReadyNow()) {
                prefs.refresh(); loadAssets(); builtTab = -1;
                toast(Tr.s("Arquivo do jogo reconectado!", "Game file relinked!"));
                invalidate(); return;
            }
        }
        files.inspect(uris, () -> post(() -> {
            builtTab = -1;
            if ((!prefs.installed() || !prefs.romfsReadyNow()) && prefs.keysPresent() && files.readyToConvert()) {
                act.requestNotifPermission();
                panel = 0;
                ConvertService.startReal(act, files.pickedUris());
            } else if (!files.readyToConvert()) {
                toast(Tr.s("Jogo base Monster Hunter Rise não encontrado nos arquivos", "Monster Hunter Rise base game not found in selected files"));
            }
            invalidate();
        }));
        builtTab = -1; invalidate();
    }
}
