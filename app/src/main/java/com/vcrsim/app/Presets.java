package com.vcrsim.app;

import android.graphics.Bitmap;

import com.google.zxing.BarcodeFormat;
import com.google.zxing.BinaryBitmap;
import com.google.zxing.DecodeHintType;
import com.google.zxing.EncodeHintType;
import com.google.zxing.RGBLuminanceSource;
import com.google.zxing.common.BitMatrix;
import com.google.zxing.common.GlobalHistogramBinarizer;
import com.google.zxing.common.HybridBinarizer;
import com.google.zxing.qrcode.QRCodeReader;
import com.google.zxing.qrcode.QRCodeWriter;
import com.google.zxing.qrcode.decoder.ErrorCorrectionLevel;

import java.util.EnumMap;
import java.util.LinkedHashMap;
import java.util.Map;

final class Presets {
    static final String MAGIC = "VCR1";

    static final class P {
        String name = "preset", base = "";
        int gen = 1;
        final Map<String, Double> vals = new LinkedHashMap<>();
    }

    private Presets() {
    }

    static String clean(String s) {
        return s.replace('|', ' ').replace('\n', ' ').trim();
    }

    static String encode(P p) {
        StringBuilder sb = new StringBuilder(MAGIC).append('|').append(clean(p.name)).append('|').append(clean(p.base)).append('|').append(p.gen).append('|');
        boolean first = true;
        for (Map.Entry<String, Double> e : p.vals.entrySet()) {
            if (!first) sb.append(',');
            first = false;
            sb.append(e.getKey()).append('=').append((float) (double) e.getValue());
        }
        return sb.toString();
    }

    static P decode(String s) {
        if (s == null) return null;
        String[] f = s.trim().split("\\|", -1);
        if (f.length < 5 || !MAGIC.equals(f[0])) return null;
        try {
            P p = new P();
            p.name = f[1].isEmpty() ? "preset" : f[1];
            p.base = f[2];
            p.gen = Math.max(1, Math.min(8, Integer.parseInt(f[3])));
            if (!f[4].isEmpty()) {
                for (String kv : f[4].split(",")) {
                    int i = kv.indexOf('=');
                    if (i <= 0) continue;
                    p.vals.put(kv.substring(0, i), Double.parseDouble(kv.substring(i + 1)));
                }
            }
            return p;
        } catch (Exception e) {
            return null;
        }
    }

    static Bitmap qr(String text, int size) throws Exception {
        Map<EncodeHintType, Object> hints = new EnumMap<>(EncodeHintType.class);
        hints.put(EncodeHintType.ERROR_CORRECTION, ErrorCorrectionLevel.M);
        hints.put(EncodeHintType.MARGIN, 3);
        hints.put(EncodeHintType.CHARACTER_SET, "UTF-8");
        BitMatrix m = new QRCodeWriter().encode(text, BarcodeFormat.QR_CODE, size, size, hints);
        int w = m.getWidth(), h = m.getHeight();
        int[] px = new int[w * h];
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) px[y * w + x] = m.get(x, y) ? 0xFF000000 : 0xFFFFFFFF;
        return Bitmap.createBitmap(px, w, h, Bitmap.Config.ARGB_8888);
    }

    static String scan(Bitmap b) {
        int w = b.getWidth(), h = b.getHeight();
        int[] px = new int[w * h];
        b.getPixels(px, 0, w, 0, 0, w, h);
        Map<DecodeHintType, Object> hints = new EnumMap<>(DecodeHintType.class);
        hints.put(DecodeHintType.TRY_HARDER, Boolean.TRUE);
        hints.put(DecodeHintType.CHARACTER_SET, "UTF-8");
        RGBLuminanceSource src = new RGBLuminanceSource(w, h, px);
        try {
            return new QRCodeReader().decode(new BinaryBitmap(new HybridBinarizer(src)), hints).getText();
        } catch (Exception ignored) {
        }
        try {
            return new QRCodeReader().decode(new BinaryBitmap(new GlobalHistogramBinarizer(src)), hints).getText();
        } catch (Exception ignored) {
        }
        try {
            return new QRCodeReader().decode(new BinaryBitmap(new HybridBinarizer(src.invert())), hints).getText();
        } catch (Exception ignored) {
        }
        return null;
    }
}
