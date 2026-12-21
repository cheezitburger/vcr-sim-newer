package com.vcrsim.app;

import android.content.Context;
import android.graphics.Rect;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaMetadataRetriever;
import android.net.Uri;

import java.nio.ByteBuffer;

final class VideoDecoder {
    final double durationSec;
    final int rotation;

    private final Context ctx;
    private final Uri uri;
    private final boolean loop;
    private final long handle;
    private final boolean fit;
    private volatile boolean running = true;
    private Thread thread;
    private volatile Throwable error;
    private volatile boolean pushedOne;

    VideoDecoder(Context ctx, Uri uri, boolean loop, long handle, boolean fit) throws Exception {
        this.ctx = ctx;
        this.uri = uri;
        this.loop = loop;
        this.handle = handle;
        this.fit = fit;
        MediaExtractor ex = new MediaExtractor();
        ex.setDataSource(ctx, uri, null);
        int ti = findTrack(ex, "video/");
        if (ti < 0) {
            ex.release();
            throw new IllegalArgumentException("no video track");
        }
        MediaFormat f = ex.getTrackFormat(ti);
        long dur = f.containsKey(MediaFormat.KEY_DURATION) ? f.getLong(MediaFormat.KEY_DURATION) : 0;
        int rot = f.containsKey(MediaFormat.KEY_ROTATION) ? f.getInteger(MediaFormat.KEY_ROTATION) : -1;
        ex.release();
        if (rot < 0 || dur <= 0) {
            MediaMetadataRetriever mr = new MediaMetadataRetriever();
            try {
                mr.setDataSource(ctx, uri);
                if (rot < 0) {
                    String r = mr.extractMetadata(MediaMetadataRetriever.METADATA_KEY_VIDEO_ROTATION);
                    rot = r != null ? Integer.parseInt(r) : 0;
                }
                if (dur <= 0) {
                    String d = mr.extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION);
                    dur = d != null ? Long.parseLong(d) * 1000L : 0;
                }
            } catch (Exception ignored) {
            } finally {
                try {
                    mr.release();
                } catch (Exception ignored) {
                }
            }
        }
        rotation = Math.max(0, rot);
        durationSec = dur / 1e6;
    }

    static int findTrack(MediaExtractor ex, String prefix) {
        for (int i = 0; i < ex.getTrackCount(); i++) {
            String m = ex.getTrackFormat(i).getString(MediaFormat.KEY_MIME);
            if (m != null && m.startsWith(prefix)) return i;
        }
        return -1;
    }

    void start() {
        thread = new Thread(this::run, "vcr-decode");
        thread.start();
    }

    void stop() {
        running = false;
        if (thread != null) {
            try {
                thread.join(3000);
            } catch (InterruptedException ignored) {
            }
        }
    }

    Throwable error() {
        return error;
    }

    private void run() {
        MediaExtractor ex = null;
        MediaCodec codec = null;
        try {
            Native.crumb("decoder: opening video");
            ex = new MediaExtractor();
            ex.setDataSource(ctx, uri, null);
            int ti = findTrack(ex, "video/");
            ex.selectTrack(ti);
            MediaFormat fmt = ex.getTrackFormat(ti);
            int w = fmt.getInteger(MediaFormat.KEY_WIDTH), h = fmt.getInteger(MediaFormat.KEY_HEIGHT);
            final boolean hd = Math.min(w, h) > 576;
            String mime = fmt.getString(MediaFormat.KEY_MIME);
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
            codec = MediaCodec.createDecoderByType(mime);
            Native.crumb("decoder: configuring " + mime + " " + w + "x" + h + " rot " + rotation + " codec " + codec.getName());
            codec.configure(fmt, null, null, 0);
            codec.start();
            Native.crumb("decoder: running " + codec.getName());
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            boolean inEos = false;
            double offset = 0, lastRaw = 0, firstRaw = -1, frameDur = 1 / 30.0;
            int frames = 0;
            while (running) {
                if (!inEos) {
                    int ii = codec.dequeueInputBuffer(5000);
                    if (ii >= 0) {
                        ByteBuffer ib = codec.getInputBuffer(ii);
                        int n = ex.readSampleData(ib, 0);
                        if (n < 0) {
                            codec.queueInputBuffer(ii, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                            inEos = true;
                        } else {
                            codec.queueInputBuffer(ii, 0, n, ex.getSampleTime(), 0);
                            ex.advance();
                        }
                    }
                }
                int oi = codec.dequeueOutputBuffer(info, 5000);
                if (oi < 0) continue;
                boolean eos = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                if (info.size > 0) {
                    double raw = info.presentationTimeUs / 1e6;
                    if (firstRaw < 0) firstRaw = raw;
                    if (frames > 0 && raw > lastRaw) frameDur = 0.9 * frameDur + 0.1 * Math.min(0.2, raw - lastRaw);
                    lastRaw = Math.max(lastRaw, raw);
                    frames++;
                    double pts = offset + raw - firstRaw;
                    Image img = codec.getOutputImage(oi);
                    if (img != null) {
                        try {
                            Image.Plane[] p = img.getPlanes();
                            if (!pushedOne) Native.crumb("decoder: first frame " + img.getWidth() + "x" + img.getHeight() + " fmt " + img.getFormat() + " pix " + p[1].getPixelStride());
                            pushedOne = true;
                            Rect c = img.getCropRect();
                            boolean ok = Native.pushYUV(handle, p[0].getBuffer(), p[1].getBuffer(), p[2].getBuffer(), p[0].getRowStride(),
                                    p[1].getRowStride(), p[1].getPixelStride(), c.left, c.top, c.right, c.bottom, rotation, fit ? 1 : 0, hd, pts);
                            if (!ok) running = false;
                        } finally {
                            img.close();
                        }
                    } else if (!pushedOne) {
                        Native.crumb("decoder: no image from " + codec.getName());
                        error = new IllegalStateException("this phone's decoder gives no readable frames");
                        running = false;
                    }
                }
                codec.releaseOutputBuffer(oi, false);
                if (eos) {
                    if (loop && frames > 0) {
                        offset += lastRaw - firstRaw + frameDur;
                        lastRaw = 0;
                        firstRaw = -1;
                        frames = 0;
                        ex.seekTo(0, MediaExtractor.SEEK_TO_CLOSEST_SYNC);
                        codec.flush();
                        inEos = false;
                    } else {
                        break;
                    }
                }
            }
        } catch (Throwable t) {
            error = t;
            Native.crumb("decoder error: " + t);
        } finally {
            Native.endOfStream(handle);
            try {
                if (codec != null) {
                    codec.stop();
                    codec.release();
                }
            } catch (Exception ignored) {
            }
            if (ex != null) ex.release();
        }
    }
}
