package com.vcrsim.app;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.net.Uri;
import android.os.Environment;
import android.os.ParcelFileDescriptor;
import android.provider.MediaStore;

import java.io.File;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.Map;

final class Renderer {
    interface Listener {
        void progress(String stage, float frac, int[] argb);
    }

    interface Progress {
        void at(float frac);
    }

    static final int W = 720, H = 480;
    static final double FPS = 30000.0 / 1001.0;

    private final Context ctx;
    private final Uri src;
    private final int gen;
    private final Map<String, Double> tweaks;
    private final boolean vcrAudio, deint, fit;
    private volatile boolean cancel;
    volatile boolean hold;
    private final Uri over;
    private final double overSec;
    private final java.util.concurrent.ConcurrentLinkedQueue<Uri> asked = new java.util.concurrent.ConcurrentLinkedQueue<>();
    private final List<Take> takes = new java.util.concurrent.CopyOnWriteArrayList<>();
    volatile long handle;

    Renderer(Context ctx, Uri src, int gen, Map<String, Double> tweaks, boolean vcrAudio, boolean deint, boolean fit, Uri over, double overSec) {
        this.ctx = ctx;
        this.src = src;
        this.gen = gen;
        this.tweaks = tweaks;
        this.vcrAudio = vcrAudio;
        this.deint = deint;
        this.fit = fit;
        this.over = over;
        this.overSec = overSec;
    }

    void recordOver(Uri u) {
        asked.add(u);
    }

    void cancel() {
        cancel = true;
        synchronized (MainActivity.HL) {
            long h = handle;
            if (h != 0) {
                Native.closeSource(h);
                for (Take t : takes) t.close();
            }
        }
    }

    Uri run(Listener l) throws Exception {
        File tmp = new File(ctx.getCacheDir(), "vcr_video_tmp.mp4");
        long h = Native.create();
        handle = h;
        VideoDecoder dec = null;
        try {
            dec = new VideoDecoder(ctx, src, false, h, fit);
            dec.start();
            Native.start(h, gen, 1, tweaks);
            for (Map.Entry<String, Double> e : tweaks.entrySet()) Native.setParam(h, e.getKey(), e.getValue());
            int nframes = (int) Math.ceil(dec.durationSec * FPS);
            if (nframes <= 0) nframes = 1;
            final double length = encodeVideo(h, nframes, tmp, l) / FPS;
            if (cancel) return null;
            float[] audio = null;
            if (vcrAudio || !takes.isEmpty()) {
                l.progress("decoding audio", 0, null);
                float[] x = decodeAudio48kMono(src);
                boolean sound = x != null;
                float[][] add = new float[takes.size()][];
                for (int i = 0; i < add.length; i++) {
                    add[i] = decodeAudio48kMono(takes.get(i).uri);
                    sound |= add[i] != null;
                }
                if (sound && add.length > 0) {
                    x = java.util.Arrays.copyOf(x != null ? x : new float[0], (int) (length * 48000));
                    for (int i = 0; i < add.length; i++) {
                        long j0 = Native.overStart(h, i);
                        if (j0 >= 0) x = Native.overAudio(h, x, add[i], j0 / (2 * FPS), takes.get(i).durationSec);
                    }
                    x = java.util.Arrays.copyOf(x, (int) (length * 48000));
                }
                if (x != null && !vcrAudio) {
                    audio = x;
                } else if (x != null && x.length > 4800) {
                    l.progress("simulating the audio track", 0, null);
                    final boolean[] busy = {true};
                    Thread poll = new Thread(() -> {
                        while (busy[0]) {
                            l.progress("simulating the audio track", Native.audioProgress(), null);
                            try {
                                Thread.sleep(150);
                            } catch (InterruptedException e) {
                                return;
                            }
                        }
                    }, "vcr-audio-progress");
                    poll.start();
                    try {
                        audio = Native.audio(h, x, 0);
                    } finally {
                        busy[0] = false;
                        poll.interrupt();
                        poll.join(500);
                    }
                }
            }
            if (cancel) return null;
            l.progress("saving", 0, null);
            return saveToGallery(ctx, tmp, audio, takes.isEmpty() ? src : null, f -> l.progress("saving", f, null));
        } finally {
            Native.closeSource(h);
            for (Take t : takes) t.close();
            if (dec != null) dec.stop();
            synchronized (MainActivity.HL) {
                handle = 0;
            }
            Native.destroy(h);
            for (Take t : takes) t.free();
            tmp.delete();
        }
    }

    private int encodeVideo(long h, int nframes, File out, Listener l) throws Exception {
        double fps = deint ? 2 * FPS : FPS;
        MediaFormat f = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, W, H);
        f.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
        f.setInteger(MediaFormat.KEY_BIT_RATE, deint ? 16_000_000 : 10_000_000);
        f.setFloat(MediaFormat.KEY_FRAME_RATE, (float) fps);
        f.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        MediaCodec enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
        enc.configure(f, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        enc.start();
        MediaMuxer mux = new MediaMuxer(out.getAbsolutePath(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
        int[] track = {-1};
        boolean[] started = {false};
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        int[] argb = new int[W * H];
        long outIndex = 0;
        boolean planned = over != null;
        try {
            for (int i = 0; i < nframes && !cancel; i++) {
                while (hold && !cancel) Thread.sleep(20);
                Uri u = asked.poll();
                if (u == null && planned && i >= overSec * FPS) u = over;
                if (u != null) {
                    planned = false;
                    takes.add(new Take(ctx, u, false, fit, h));
                }
                boolean show = (i % 3) == 0;
                Native.nextFrame(h, show ? argb : null);
                int last = takes.size() - 1;
                while (last >= 0 && Native.overStart(h, last) < 0) last--;
                if (last >= 0) {
                    double d = takes.get(last).durationSec;
                    long end = Native.overEnd(h);
                    if (d > 0) nframes = (int) (Native.overStart(h, last) / 2 + Math.ceil(d * FPS));
                    if (end >= 0) nframes = d > 0 ? (int) Math.min(nframes, (end - 1) / 2) : (int) ((end - 1) / 2);
                }
                int[] fields = deint ? new int[]{0, 1} : new int[]{-1};
                for (int fld : fields) {
                    int ii;
                    while ((ii = enc.dequeueInputBuffer(10000)) < 0) {
                        drain(enc, mux, info, track, started, false);
                        if (cancel) return nframes;
                    }
                    Image im = enc.getInputImage(ii);
                    Image.Plane[] p = im.getPlanes();
                    Native.fillYUV(h, fld, p[0].getBuffer(), p[1].getBuffer(), p[2].getBuffer(), p[0].getRowStride(),
                            p[1].getRowStride(), p[1].getPixelStride());
                    long pts = (long) (outIndex * 1e6 / fps);
                    outIndex++;
                    enc.queueInputBuffer(ii, 0, W * H * 3 / 2, pts, 0);
                    drain(enc, mux, info, track, started, false);
                }
                l.progress("rendering", (i + 1) / (float) nframes, show ? argb : null);
            }
            int ii;
            while ((ii = enc.dequeueInputBuffer(10000)) < 0) drain(enc, mux, info, track, started, false);
            enc.queueInputBuffer(ii, 0, 0, (long) (outIndex * 1e6 / fps), MediaCodec.BUFFER_FLAG_END_OF_STREAM);
            drain(enc, mux, info, track, started, true);
            return nframes;
        } finally {
            enc.stop();
            enc.release();
            if (started[0]) mux.stop();
            mux.release();
        }
    }

    private static void drain(MediaCodec enc, MediaMuxer mux, MediaCodec.BufferInfo info, int[] track, boolean[] started, boolean untilEos) {
        while (true) {
            int oi = enc.dequeueOutputBuffer(info, untilEos ? 10000 : 0);
            if (oi == MediaCodec.INFO_TRY_AGAIN_LATER) {
                if (!untilEos) return;
                continue;
            }
            if (oi == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                track[0] = mux.addTrack(enc.getOutputFormat());
                mux.start();
                started[0] = true;
                continue;
            }
            if (oi < 0) continue;
            ByteBuffer b = enc.getOutputBuffer(oi);
            if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) info.size = 0;
            if (info.size > 0 && started[0] && b != null) {
                b.position(info.offset);
                b.limit(info.offset + info.size);
                mux.writeSampleData(track[0], b, info);
            }
            enc.releaseOutputBuffer(oi, false);
            if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) return;
        }
    }

    private float[] decodeAudio48kMono(Uri file) throws Exception {
        MediaExtractor ex = new MediaExtractor();
        ex.setDataSource(ctx, file, null);
        int ti = VideoDecoder.findTrack(ex, "audio/");
        if (ti < 0) {
            ex.release();
            return null;
        }
        ex.selectTrack(ti);
        MediaFormat fmt = ex.getTrackFormat(ti);
        MediaCodec dec = MediaCodec.createDecoderByType(fmt.getString(MediaFormat.KEY_MIME));
        dec.configure(fmt, null, null, 0);
        dec.start();
        FloatList mono = new FloatList();
        int sr = fmt.getInteger(MediaFormat.KEY_SAMPLE_RATE), ch = fmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT);
        boolean isFloat = false;
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        boolean inEos = false;
        try {
            while (!cancel) {
                if (!inEos) {
                    int ii = dec.dequeueInputBuffer(5000);
                    if (ii >= 0) {
                        int n = ex.readSampleData(dec.getInputBuffer(ii), 0);
                        if (n < 0) {
                            dec.queueInputBuffer(ii, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                            inEos = true;
                        } else {
                            dec.queueInputBuffer(ii, 0, n, ex.getSampleTime(), 0);
                            ex.advance();
                        }
                    }
                }
                int oi = dec.dequeueOutputBuffer(info, 5000);
                if (oi == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    MediaFormat of = dec.getOutputFormat();
                    sr = of.getInteger(MediaFormat.KEY_SAMPLE_RATE);
                    ch = of.getInteger(MediaFormat.KEY_CHANNEL_COUNT);
                    isFloat = of.containsKey(MediaFormat.KEY_PCM_ENCODING) && of.getInteger(MediaFormat.KEY_PCM_ENCODING) == 4;
                } else if (oi >= 0) {
                    ByteBuffer b = dec.getOutputBuffer(oi);
                    if (b != null && info.size > 0) {
                        b.position(info.offset);
                        b.limit(info.offset + info.size);
                        ByteBuffer o = b.slice().order(ByteOrder.LITTLE_ENDIAN);
                        if (isFloat) {
                            int n = info.size / 4 / ch;
                            for (int i = 0; i < n; i++) {
                                float s = 0;
                                for (int c = 0; c < ch; c++) s += o.getFloat((i * ch + c) * 4);
                                mono.add(s / ch);
                            }
                        } else {
                            int n = info.size / 2 / ch;
                            for (int i = 0; i < n; i++) {
                                float s = 0;
                                for (int c = 0; c < ch; c++) s += o.getShort((i * ch + c) * 2);
                                mono.add(s / (32768f * ch));
                            }
                        }
                    }
                    dec.releaseOutputBuffer(oi, false);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) break;
                }
            }
        } finally {
            dec.stop();
            dec.release();
            ex.release();
        }
        return resample(mono.toArray(), sr, 48000);
    }

    static float[] resample(float[] x, int from, int to) {
        if (from == to || x.length == 0) return x;
        int n = (int) ((long) x.length * to / from);
        float[] y = new float[n];
        double step = (double) from / to;
        double cut = Math.min(1.0, (double) to / from);
        int taps = 16;
        for (int i = 0; i < n; i++) {
            double pos = i * step;
            int c = (int) Math.floor(pos);
            double acc = 0, ws = 0;
            for (int k = c - taps + 1; k <= c + taps; k++) {
                if (k < 0 || k >= x.length) continue;
                double d = (pos - k) * cut;
                double sinc = Math.abs(d) < 1e-9 ? 1.0 : Math.sin(Math.PI * d) / (Math.PI * d);
                double win = 0.5 + 0.5 * Math.cos(Math.PI * (pos - k) / (taps + 1));
                double wv = sinc * win;
                acc += x[k] * wv;
                ws += wv;
            }
            y[i] = (float) (ws != 0 ? acc / ws : 0);
        }
        return y;
    }

    private static final class Sample {
        final byte[] data;
        final long pts;
        final int flags;

        Sample(byte[] d, long p, int f) {
            data = d;
            pts = p;
            flags = f;
        }
    }

    static List<Sample> encodeAac(float[] y, MediaFormat[] fmtOut, Progress pr) throws Exception {
        MediaFormat f = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, 48000, 1);
        f.setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC);
        f.setInteger(MediaFormat.KEY_BIT_RATE, 160_000);
        f.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 16384);
        MediaCodec enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC);
        enc.configure(f, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        enc.start();
        List<Sample> out = new ArrayList<>();
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        int pos = 0;
        boolean inEos = false;
        try {
            while (true) {
                if (!inEos) {
                    int ii = enc.dequeueInputBuffer(5000);
                    if (ii >= 0) {
                        ByteBuffer ib = enc.getInputBuffer(ii);
                        ib.clear();
                        ib.order(ByteOrder.LITTLE_ENDIAN);
                        int n = Math.min(y.length - pos, Math.min(ib.capacity() / 2, 4096));
                        long pts = (long) (pos * 1e6 / 48000);
                        if (n <= 0) {
                            enc.queueInputBuffer(ii, 0, 0, pts, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                            inEos = true;
                        } else {
                            for (int i = 0; i < n; i++) {
                                float s = Math.max(-1f, Math.min(1f, y[pos + i]));
                                ib.putShort((short) Math.round(s * 32767f));
                            }
                            enc.queueInputBuffer(ii, 0, n * 2, pts, 0);
                            pos += n;
                            if (pr != null) pr.at(pos / (float) y.length);
                        }
                    }
                }
                int oi = enc.dequeueOutputBuffer(info, 5000);
                if (oi == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    fmtOut[0] = enc.getOutputFormat();
                } else if (oi >= 0) {
                    ByteBuffer b = enc.getOutputBuffer(oi);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0 && info.size > 0 && b != null) {
                        byte[] d = new byte[info.size];
                        b.position(info.offset);
                        b.get(d);
                        out.add(new Sample(d, info.presentationTimeUs, info.flags));
                    }
                    enc.releaseOutputBuffer(oi, false);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) break;
                }
            }
        } finally {
            enc.stop();
            enc.release();
        }
        return out;
    }

    static Uri saveToGallery(Context ctx, File video, float[] audio, Uri src, Progress pr) throws Exception {
        final float split = audio != null ? 0.6f : 0f;
        final long total = Math.max(1, video.length());
        long done_bytes = 0;
        String name = "vcr_" + new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(new Date()) + ".mp4";
        ContentValues cv = new ContentValues();
        cv.put(MediaStore.Video.Media.DISPLAY_NAME, name);
        cv.put(MediaStore.Video.Media.MIME_TYPE, "video/mp4");
        cv.put(MediaStore.Video.Media.RELATIVE_PATH, Environment.DIRECTORY_MOVIES + "/vcr_sim");
        cv.put(MediaStore.Video.Media.IS_PENDING, 1);
        ContentResolver cr = ctx.getContentResolver();
        Uri dst = cr.insert(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, cv);
        if (dst == null) throw new IllegalStateException("could not create the output file");
        List<Sample> aac = null;
        MediaFormat[] aacFmt = {null};
        if (audio != null) aac = encodeAac(audio, aacFmt, pr == null ? null : f -> pr.at(f * split));
        MediaExtractor vx = new MediaExtractor();
        vx.setDataSource(video.getAbsolutePath());
        vx.selectTrack(0);
        MediaExtractor ax = null;
        int axTrack = -1;
        if (aac == null && src != null) {
            ax = new MediaExtractor();
            ax.setDataSource(ctx, src, null);
            axTrack = VideoDecoder.findTrack(ax, "audio/");
            if (axTrack >= 0) ax.selectTrack(axTrack);
            else {
                ax.release();
                ax = null;
            }
        }
        try (ParcelFileDescriptor pfd = cr.openFileDescriptor(dst, "rw")) {
            MediaMuxer mux = new MediaMuxer(pfd.getFileDescriptor(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
            int vt = mux.addTrack(vx.getTrackFormat(0));
            int at = -1;
            if (aac != null && aacFmt[0] != null) at = mux.addTrack(aacFmt[0]);
            else if (ax != null) at = mux.addTrack(ax.getTrackFormat(axTrack));
            mux.start();
            ByteBuffer buf = ByteBuffer.allocate(4 << 20);
            MediaCodec.BufferInfo bi = new MediaCodec.BufferInfo();
            long vEnd = 0;
            while (true) {
                int n = vx.readSampleData(buf, 0);
                if (n < 0) break;
                bi.set(0, n, vx.getSampleTime(), (vx.getSampleFlags() & MediaExtractor.SAMPLE_FLAG_SYNC) != 0 ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0);
                vEnd = Math.max(vEnd, bi.presentationTimeUs);
                mux.writeSampleData(vt, buf, bi);
                vx.advance();
                done_bytes += n;
                if (pr != null) pr.at(split + (1 - split) * 0.95f * Math.min(1f, done_bytes / (float) total));
            }
            if (at >= 0 && aac != null) {
                for (Sample s : aac) {
                    if (s.pts > vEnd + 100_000) break;
                    ByteBuffer b = ByteBuffer.wrap(s.data);
                    bi.set(0, s.data.length, s.pts, 0);
                    mux.writeSampleData(at, b, bi);
                }
            } else if (at >= 0) {
                while (true) {
                    int n = ax.readSampleData(buf, 0);
                    if (n < 0 || ax.getSampleTime() > vEnd + 100_000) break;
                    bi.set(0, n, ax.getSampleTime(), 0);
                    mux.writeSampleData(at, buf, bi);
                    ax.advance();
                }
            }
            mux.stop();
            mux.release();
        } finally {
            vx.release();
            if (ax != null) ax.release();
        }
        ContentValues done = new ContentValues();
        done.put(MediaStore.Video.Media.IS_PENDING, 0);
        cr.update(dst, done, null, null);
        if (pr != null) pr.at(1f);
        return dst;
    }

    static final class FloatList {
        float[] a = new float[1 << 16];
        int n;

        void add(float v) {
            if (n == a.length) a = java.util.Arrays.copyOf(a, a.length * 2);
            a[n++] = v;
        }

        float[] toArray() {
            return java.util.Arrays.copyOf(a, n);
        }
    }
}
