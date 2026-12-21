package com.vcrsim.app;

import android.annotation.SuppressLint;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.media.MediaRecorder;

import java.io.File;
import java.nio.ByteBuffer;

final class LiveRecorder {
    private final boolean deint;
    private final File out;
    private MediaCodec enc;
    private MediaMuxer mux;
    private final int[] track = {-1};
    private final boolean[] started = {false};
    private final MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
    private long t0;
    private long lastPts = -1;
    private AudioRecord mic;
    private Thread micThread;
    private volatile boolean micOn;
    private final Renderer.FloatList pcm = new Renderer.FloatList();
    final long fieldStart;
    private volatile boolean paused;
    private long pausedAt, pausedTotal;

    void pause() {
        if (paused) return;
        paused = true;
        pausedAt = System.nanoTime();
    }

    void resume() {
        if (!paused) return;
        pausedTotal += System.nanoTime() - pausedAt;
        paused = false;
    }

    LiveRecorder(File out, boolean deint, long fieldStart) {
        this.out = out;
        this.deint = deint;
        this.fieldStart = fieldStart;
    }

    @SuppressLint("MissingPermission")
    void start(boolean withMic) throws Exception {
        double fps = deint ? 2 * Renderer.FPS : Renderer.FPS;
        MediaFormat f = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, Renderer.W, Renderer.H);
        f.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
        f.setInteger(MediaFormat.KEY_BIT_RATE, deint ? 16_000_000 : 10_000_000);
        f.setFloat(MediaFormat.KEY_FRAME_RATE, (float) fps);
        f.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
        enc.configure(f, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        enc.start();
        mux = new MediaMuxer(out.getAbsolutePath(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
        if (withMic) {
            int min = AudioRecord.getMinBufferSize(48000, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
            mic = new AudioRecord(MediaRecorder.AudioSource.CAMCORDER, 48000, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT,
                    Math.max(min, 48000));
            if (mic.getState() != AudioRecord.STATE_INITIALIZED) {
                mic.release();
                mic = null;
            }
        }
        t0 = System.nanoTime();
        if (mic != null) {
            micOn = true;
            mic.startRecording();
            micThread = new Thread(() -> {
                short[] buf = new short[2048];
                while (micOn) {
                    int n = mic.read(buf, 0, buf.length);
                    if (n <= 0 || paused) continue;
                    synchronized (pcm) {
                        for (int i = 0; i < n; i++) pcm.add(buf[i] / 32768f);
                    }
                }
            }, "vcr-mic");
            micThread.start();
        }
    }

    void addFrame(long h) {
        if (paused) return;
        long now = (System.nanoTime() - t0 - pausedTotal) / 1000;
        int[] fields = deint ? new int[]{0, 1} : new int[]{-1};
        long half = (long) (1e6 / (2 * Renderer.FPS));
        for (int k = 0; k < fields.length; k++) {
            long pts = now + k * half;
            if (pts <= lastPts) pts = lastPts + 1;
            lastPts = pts;
            int ii = enc.dequeueInputBuffer(20000);
            if (ii < 0) {
                drain(false);
                continue;
            }
            Image im = enc.getInputImage(ii);
            Image.Plane[] p = im.getPlanes();
            Native.fillYUV(h, fields[k], p[0].getBuffer(), p[1].getBuffer(), p[2].getBuffer(), p[0].getRowStride(), p[1].getRowStride(),
                    p[1].getPixelStride());
            enc.queueInputBuffer(ii, 0, Renderer.W * Renderer.H * 3 / 2, pts, 0);
            drain(false);
        }
    }

    float[] stopMic() {
        micOn = false;
        if (micThread != null) {
            try {
                micThread.join(1000);
            } catch (InterruptedException ignored) {
            }
        }
        if (mic != null) {
            try {
                mic.stop();
            } catch (Exception ignored) {
            }
            mic.release();
        }
        synchronized (pcm) {
            return mic != null ? pcm.toArray() : null;
        }
    }

    void finishVideo() {
        int ii;
        long guard = System.nanoTime();
        while ((ii = enc.dequeueInputBuffer(10000)) < 0 && System.nanoTime() - guard < 2_000_000_000L) drain(false);
        if (ii >= 0) enc.queueInputBuffer(ii, 0, 0, lastPts + 1, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
        drain(true);
        enc.stop();
        enc.release();
        if (started[0]) mux.stop();
        mux.release();
    }

    private void drain(boolean untilEos) {
        long guard = System.nanoTime();
        while (true) {
            int oi = enc.dequeueOutputBuffer(info, untilEos ? 10000 : 0);
            if (oi == MediaCodec.INFO_TRY_AGAIN_LATER) {
                if (!untilEos || System.nanoTime() - guard > 3_000_000_000L) return;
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
}
