package com.vcrsim.app;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Shader;
import android.view.MotionEvent;
import android.view.View;

final class CamButton extends View {
    static final int REC = 0, PAUSE = 1;

    private final int kind;
    private final float d;
    private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF r = new RectF();
    private boolean latched, touching;

    CamButton(Context c, int kind) {
        super(c);
        this.kind = kind;
        d = c.getResources().getDisplayMetrics().density;
        setClickable(true);
    }

    void setLatched(boolean on) {
        if (latched == on) return;
        latched = on;
        invalidate();
    }

    @Override
    public void setEnabled(boolean enabled) {
        super.setEnabled(enabled);
        invalidate();
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        int a = e.getActionMasked();
        if (a == MotionEvent.ACTION_DOWN) touching = true;
        if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) touching = false;
        invalidate();
        return super.onTouchEvent(e);
    }

    @Override
    protected void onDraw(Canvas c) {
        float w = getWidth(), h = getHeight();
        boolean down = latched || touching;
        float lip = 5 * d;
        float top = down ? lip - d : 0, bot = h - (down ? d : lip);
        p.setStyle(Paint.Style.FILL);
        p.setShader(null);
        p.setColor(0xFF09090B);
        c.drawRect(0, top, w, h, p);
        p.setShader(down ? new LinearGradient(0, top, 0, bot, 0xFF4A4D55, 0xFF33353B, Shader.TileMode.CLAMP)
                : new LinearGradient(0, top, 0, bot, 0xFFA6AAB4, 0xFF5A5E67, Shader.TileMode.CLAMP));
        c.drawRect(0, top, w, bot, p);
        p.setShader(null);
        p.setColor(0xFFE0201F);
        p.setAlpha(isEnabled() ? 255 : 90);
        float cx = w / 2, cy = (top + bot) / 2, g = Math.min(w, h) * 0.13f;
        if (kind == REC) {
            c.drawCircle(cx, cy, g, p);
        } else {
            float bw = g * 0.62f, bh = g * 2.0f, gap = g * 0.36f;
            r.set(cx - gap - bw, cy - bh / 2, cx - gap, cy + bh / 2);
            c.drawRect(r, p);
            r.set(cx + gap, cy - bh / 2, cx + gap + bw, cy + bh / 2);
            c.drawRect(r, p);
        }
        p.setAlpha(255);
    }
}
