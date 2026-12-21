package com.vcrsim.app;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.Typeface;

import java.util.Calendar;
import java.util.Locale;

final class DateStamp {
    static final String[] MONTHS = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
    static final int PAD = 5;

    static final class Line {
        final String text;
        final float x, base;

        Line(String text, float x, float base) {
            this.text = text;
            this.x = x;
            this.base = base;
        }
    }

    final Typeface sony, vhs;
    int[] px;
    int x, y, w, h;

    DateStamp(Context ctx) {
        sony = load(ctx, "camfont.otf");
        vhs = load(ctx, "tcfont.otf");
    }

    static Typeface load(Context ctx, String name) {
        try {
            return Typeface.createFromAsset(ctx.getAssets(), name);
        } catch (Exception e) {
            return Typeface.create(Typeface.MONOSPACE, Typeface.BOLD);
        }
    }

    static String[] lines(long millis) {
        Calendar c = Calendar.getInstance();
        c.setTimeInMillis(millis);
        return new String[]{String.format(Locale.US, "%2d %2d %4d", c.get(Calendar.DAY_OF_MONTH), c.get(Calendar.MONTH) + 1, c.get(Calendar.YEAR)),
                String.format(Locale.US, "%2d:%02d:%02d", c.get(Calendar.HOUR_OF_DAY), c.get(Calendar.MINUTE), c.get(Calendar.SECOND))};
    }

    void render(long millis, int style) {
        Calendar c = Calendar.getInstance();
        c.setTimeInMillis(millis);
        int day = c.get(Calendar.DAY_OF_MONTH), mon = c.get(Calendar.MONTH), year = c.get(Calendar.YEAR);
        int hr = c.get(Calendar.HOUR_OF_DAY), mi = c.get(Calendar.MINUTE), se = c.get(Calendar.SECOND);
        Typeface tf;
        float cell, digitH;
        Line[] ls;
        if (style == 1) {
            tf = vhs;
            cell = 22.3f;
            digitH = 28;
            int h12 = hr % 12 == 0 ? 12 : hr % 12;
            ls = new Line[]{new Line(String.format(Locale.US, "%2d:%02d:%02d%s", h12, mi, se, hr < 12 ? "AM" : "PM"), 84 - cell, 379),
                    new Line(String.format(Locale.US, "%s %2d %4d", MONTHS[mon], day, year), 84, 415)};
        } else if (style == 2) {
            tf = sony;
            cell = 24.7f;
            digitH = 22;
            ls = new Line[]{new Line(String.format(Locale.US, "%2d.%2d.%02d", day, mon + 1, year % 100), 97, 420),
                    new Line(String.format(Locale.US, "%2d:%02d:%02d", hr, mi, se), 404, 420)};
        } else {
            tf = sony;
            cell = 20.3f;
            digitH = 23;
            ls = new Line[]{new Line(String.format(Locale.US, "%2d %2d %4d", day, mon + 1, year), 639 - 10 * cell, 387),
                    new Line(String.format(Locale.US, "%2d:%02d:%02d", hr, mi, se), 639 - 8 * cell, 420)};
        }
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        p.setTypeface(tf);
        p.setTextSize(100);
        Rect b = new Rect();
        p.getTextBounds("0", 0, 1, b);
        p.setTextSize(100f * digitH / Math.max(1, b.height()));
        float adv = p.measureText("0");
        p.setTextScaleX(adv > 0 ? cell * 0.94f / adv : 1f);
        float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
        for (Line l : ls) {
            minX = Math.min(minX, l.x);
            maxX = Math.max(maxX, l.x + l.text.length() * cell);
            minY = Math.min(minY, l.base - digitH);
            maxY = Math.max(maxY, l.base);
        }
        int ox = (int) Math.floor(minX) - PAD, oy = (int) Math.floor(minY) - PAD;
        int bw = (int) Math.ceil(maxX) + PAD - ox, bh = (int) Math.ceil(maxY) + PAD + 4 - oy;
        Bitmap bm = Bitmap.createBitmap(bw, bh, Bitmap.Config.ARGB_8888);
        Canvas cv = new Canvas(bm);
        p.setStrokeJoin(Paint.Join.ROUND);
        float dot = digitH * 0.16f;
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 0) {
                p.setStyle(Paint.Style.STROKE);
                p.setStrokeWidth(4f);
                p.setColor(0xFF0C0C0C);
            } else {
                p.setStyle(Paint.Style.FILL);
                p.setColor(0xFFE2E2E2);
            }
            for (Line l : ls) {
                for (int i = 0; i < l.text.length(); i++) {
                    String ch = l.text.substring(i, i + 1);
                    if (ch.equals(" ")) continue;
                    float cx = l.x + (i + 0.5f) * cell - ox, by = l.base - oy;
                    if (!p.hasGlyph(ch)) {
                        if (ch.equals(":")) {
                            cv.drawRect(cx - dot / 2, by - digitH * 0.72f, cx + dot / 2, by - digitH * 0.72f + dot, p);
                            cv.drawRect(cx - dot / 2, by - digitH * 0.28f - dot, cx + dot / 2, by - digitH * 0.28f, p);
                        } else if (ch.equals(".")) {
                            cv.drawRect(cx - dot / 2, by - dot, cx + dot / 2, by, p);
                        }
                        continue;
                    }
                    cv.drawText(ch, cx - p.measureText(ch) / 2, by, p);
                }
            }
        }
        px = new int[bw * bh];
        bm.getPixels(px, 0, bw, 0, 0, bw, bh);
        bm.recycle();
        w = bw;
        h = bh;
        x = ox;
        y = oy;
    }
}
