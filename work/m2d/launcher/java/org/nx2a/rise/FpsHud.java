package org.nx2a.rise;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Insets;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.Build;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.widget.FrameLayout;

/** Monster Hunter Rise styled hardware-accurate FPS counter badge (top-center safe area).
 *  Non-interactive (passes all touches through), zero-allocation onDraw, redraws only when FPS changes. */
final class FpsHud extends View {
    private static final int BG_FILL     = 0xCC0A0D14;
    private static final int GOLD_BORDER = 0xC8A48B56;
    private static final int GOLD_INNER  = 0x55D4BA7A;
    private static final int GOLD_LABEL  = 0xFFD9B864;
    private static final int TEXT_GOOD   = 0xFFF4E9CE;
    private static final int TEXT_WARN   = 0xFFF5C469;
    private static final int TEXT_LOW    = 0xFFEA6E5E;

    private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint tpNum = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint tpUnit = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF box = new RectF();
    private final Path diamond = new Path();
    private int shownFps = -1;
    private String numText = "--";
    private int marginTop;

    FpsHud(Context ctx) {
        super(ctx);
        Typeface font = TouchOverlay.loadRiseFont(ctx);
        tpNum.setTypeface(font);
        tpNum.setTextSize(dp(15f));
        tpNum.setTextAlign(Paint.Align.RIGHT);
        tpNum.setShadowLayer(dp(1.5f), 0, dp(0.8f), 0xCC000000);

        tpUnit.setTypeface(font);
        tpUnit.setTextSize(dp(10.5f));
        tpUnit.setTextAlign(Paint.Align.LEFT);
        tpUnit.setColor(GOLD_LABEL);
        tpUnit.setShadowLayer(dp(1.5f), 0, dp(0.8f), 0xCC000000);

        setClickable(false);
        setFocusable(false);
        marginTop = dpi(8);
        if (Build.VERSION.SDK_INT >= 30) {
            setOnApplyWindowInsetsListener((v, insets) -> {
                Insets cut = insets.getInsets(WindowInsets.Type.displayCutout());
                marginTop = cut.top + dpi(8);
                applyMargins();
                return insets;
            });
        }
    }

    FrameLayout.LayoutParams createLayoutParams() {
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(dpi(86), dpi(28));
        lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        lp.topMargin = marginTop;
        return lp;
    }

    private void applyMargins() {
        if (getLayoutParams() instanceof FrameLayout.LayoutParams) {
            FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) getLayoutParams();
            if (lp.topMargin != marginTop) {
                lp.topMargin = marginTop;
                setLayoutParams(lp);
            }
        }
    }

    void setFps10(int fps10) {
        int fps = fps10 < 0 ? -1 : (fps10 + 5) / 10;
        if (fps > 999) fps = 999;
        if (fps == shownFps) return;
        shownFps = fps;
        numText = fps < 0 ? "--" : Integer.toString(fps);
        invalidate();
    }

    @Override public boolean onTouchEvent(MotionEvent event) { return false; }

    private float dp(float n) { return n * getResources().getDisplayMetrics().density; }
    private int dpi(float n) { return Math.round(dp(n)); }

    private void drawDiamond(Canvas c, float cx, float cy, float r) {
        diamond.reset();
        diamond.moveTo(cx, cy - r);
        diamond.lineTo(cx + r, cy);
        diamond.lineTo(cx, cy + r);
        diamond.lineTo(cx - r, cy);
        diamond.close();
        c.drawPath(diamond, p);
    }

    @Override protected void onDraw(Canvas c) {
        float w = getWidth(), h = getHeight();
        if (w <= 0 || h <= 0) return;
        float pad = dp(1.5f);
        box.set(pad, pad, w - pad, h - pad);
        float rad = dp(4.5f);

        // Smoked obsidian-lacquer background
        p.setStyle(Paint.Style.FILL);
        p.setColor(BG_FILL);
        c.drawRoundRect(box, rad, rad, p);

        // Forged-gold outer border
        p.setStyle(Paint.Style.STROKE);
        p.setStrokeWidth(dp(1.1f));
        p.setColor(GOLD_BORDER);
        c.drawRoundRect(box, rad, rad, p);

        // Inner engraved hairline
        box.inset(dp(2.5f), dp(2.5f));
        p.setStrokeWidth(dp(0.6f));
        p.setColor(GOLD_INNER);
        c.drawRoundRect(box, Math.max(dp(1.5f), rad - dp(2f)), Math.max(dp(1.5f), rad - dp(2f)), p);

        // Flanking Kamura diamonds
        p.setStyle(Paint.Style.FILL);
        p.setColor(GOLD_LABEL);
        float cy = h * 0.5f;
        drawDiamond(c, dp(7.5f), cy, dp(1.8f));
        drawDiamond(c, w - dp(7.5f), cy, dp(1.8f));

        // FPS value + unit
        int col = shownFps < 0 ? TEXT_GOOD : shownFps >= 48 ? TEXT_GOOD : shownFps >= 24 ? TEXT_WARN : TEXT_LOW;
        tpNum.setColor(col);
        float splitX = w * 0.53f;
        Paint.FontMetrics fmNum = tpNum.getFontMetrics();
        float baseNum = cy - (fmNum.ascent + fmNum.descent) * 0.5f;
        c.drawText(numText, splitX, baseNum, tpNum);

        Paint.FontMetrics fmUnit = tpUnit.getFontMetrics();
        float baseUnit = cy - (fmUnit.ascent + fmUnit.descent) * 0.5f + dp(0.6f);
        c.drawText("FPS", splitX + dp(4f), baseUnit, tpUnit);
    }
}
