package com.vcrsim.app;

import java.nio.ByteBuffer;

public final class Native {
    static {
        System.loadLibrary("vcrsim");
    }

    private Native() {
    }

    public static native void init(String crashPath);

    public static native void crumb(String step);

    public static native long create();

    public static native void start(long h, int gen, long seed, String[] keys, double[] vals);

    public static void start(long h, int gen, long seed, java.util.Map<String, Double> m) {
        String[] k = new String[m.size()];
        double[] v = new double[m.size()];
        int i = 0;
        for (java.util.Map.Entry<String, Double> e : m.entrySet()) {
            k[i] = e.getKey();
            v[i++] = e.getValue();
        }
        start(h, gen, seed, k, v);
    }

    public static native void closeSource(long h);

    public static native void destroy(long h);

    public static native void endOfStream(long h);

    public static native boolean pushYUV(long h, ByteBuffer y, ByteBuffer u, ByteBuffer v, int yRow, int uvRow, int uvPix,
                                         int cropL, int cropT, int cropR, int cropB, int rotation, int mode, boolean hd,
                                         double ptsSeconds);

    public static native void nextFrame(long h, int[] argb);

    public static native void fillYUV(long h, int field, ByteBuffer y, ByteBuffer u, ByteBuffer v, int yRow, int uvRow, int uvPix);

    public static native void setParam(long h, String key, double value);

    public static native double baseValue(String key);

    public static native String dpsp();

    public static native void event(long h, String kind);

    public static native void setGen(long h, int gen);

    public static native void recordOver(long h, long take);

    public static native long overStart(long h, int i);

    public static native long overEnd(long h);

    public static native float[] overAudio(long h, float[] x, float[] take, double startSec, double lenSec);

    public static native void setMacrovision(boolean on);

    public static native float[] audio(long h, float[] mono48k, long fieldOffset);

    public static native float audioProgress();

    public static native void setStamp(long h, int[] argb, int x, int y, int w, int hh);

    public static native void setLive(long h, boolean on);

    public static native long fieldIndex(long h);

    public static native long[] liveStats(long h);

    public static native String diag(long h);
}
