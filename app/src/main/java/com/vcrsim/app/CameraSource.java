package com.vcrsim.app;

import android.content.Context;
import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Range;
import android.util.Size;

import java.util.Collections;

final class CameraSource {
    interface Errors {
        void error(String msg);
    }

    private final Context ctx;
    private final long handle;
    private final boolean front;
    private final Errors errors;
    private HandlerThread thread;
    private Handler bg;
    private CameraDevice device;
    private CameraCaptureSession session;
    private ImageReader reader;
    Size reader_size;
    private volatile int manualRot = 0;
    private volatile boolean stab;
    private volatile boolean torch;
    private CaptureRequest.Builder req;
    private Range<Integer> fpsRange;
    private int sensorRot = 90;
    private volatile boolean running;
    private final long t0 = System.nanoTime();

    CameraSource(Context ctx, long handle, boolean front, boolean stab, Errors errors) {
        this.stab = stab;
        this.ctx = ctx;
        this.handle = handle;
        this.front = front;
        this.errors = errors;
    }

    static String pickCamera(CameraManager cm, boolean front) throws CameraAccessException {
        String fallback = null;
        for (String id : cm.getCameraIdList()) {
            Integer f = cm.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
            if (f == null) continue;
            if (fallback == null) fallback = id;
            if (front && f == CameraCharacteristics.LENS_FACING_FRONT) return id;
            if (!front && f == CameraCharacteristics.LENS_FACING_BACK) return id;
        }
        return fallback;
    }

    static Size pickSize(StreamConfigurationMap map) {
        Size best = null;
        double bestScore = 1e18;
        for (Size s : map.getOutputSizes(ImageFormat.YUV_420_888)) {
            double aspect = (double) s.getWidth() / s.getHeight();
            double score = Math.abs(aspect - 4.0 / 3.0) * 4000 + Math.abs(s.getHeight() - 480);
            if (map.getOutputMinFrameDuration(ImageFormat.YUV_420_888, s) > 16_700_000L) score += 20000;
            if (s.getHeight() < 480) score += 5000;
            if (score < bestScore) {
                bestScore = score;
                best = s;
            }
        }
        return best != null ? best : new Size(640, 480);
    }

    @SuppressWarnings("MissingPermission")
    void start() throws Exception {
        running = true;
        thread = new HandlerThread("vcr-camera", android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY);
        thread.start();
        bg = new Handler(thread.getLooper());
        CameraManager cm = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
        String id = pickCamera(cm, front);
        if (id == null) throw new IllegalStateException("no camera found");
        CameraCharacteristics cc = cm.getCameraCharacteristics(id);
        Integer so = cc.get(CameraCharacteristics.SENSOR_ORIENTATION);
        sensorRot = so != null ? so : 90;
        StreamConfigurationMap map = cc.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size size = pickSize(map);
        Native.crumb("camera: " + id + " " + size.getWidth() + "x" + size.getHeight() + " sensor " + sensorRot);
        reader_size = size;
        reader = ImageReader.newInstance(size.getWidth(), size.getHeight(), ImageFormat.YUV_420_888, 3);
        reader.setOnImageAvailableListener(r -> {
            Image img = null;
            try {
                img = r.acquireLatestImage();
                if (img == null || !running) return;
                Image.Plane[] p = img.getPlanes();
                Rect c = img.getCropRect();
                int rot = (sensorRot + manualRot) % 360;
                Native.pushYUV(handle, p[0].getBuffer(), p[1].getBuffer(), p[2].getBuffer(), p[0].getRowStride(), p[1].getRowStride(),
                        p[1].getPixelStride(), c.left, c.top, c.right, c.bottom, rot, 2, Math.min(img.getWidth(), img.getHeight()) > 576,
                        img.getTimestamp() / 1e9);
            } catch (Throwable t) {
                Native.crumb("camera frame error: " + t);
            } finally {
                if (img != null) img.close();
            }
        }, bg);
        fpsRange = pickFps(cc);
        Native.crumb("camera fps " + fpsRange);
        cm.openCamera(id, new CameraDevice.StateCallback() {
            @Override
            public void onOpened(CameraDevice d) {
                device = d;
                if (!running) {
                    d.close();
                    return;
                }
                try {
                    d.createCaptureSession(Collections.singletonList(reader.getSurface()), new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession s) {
                            session = s;
                            try {
                                req = d.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                                req.addTarget(reader.getSurface());
                                if (fpsRange != null) req.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fpsRange);
                                req.set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO);
                                applyStab();
                            } catch (Exception e) {
                                errors.error("camera failed: " + e.getMessage());
                            }
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession s) {
                            errors.error("camera setup failed");
                        }
                    }, bg);
                } catch (Exception e) {
                    errors.error("camera failed: " + e.getMessage());
                }
            }

            @Override
            public void onDisconnected(CameraDevice d) {
                d.close();
            }

            @Override
            public void onError(CameraDevice d, int e) {
                d.close();
                errors.error("camera error " + e);
            }
        }, bg);
    }

    private void applyStab() {
        if (req == null || session == null) return;
        try {
            req.set(CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE,
                    stab ? CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_ON : CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_OFF);
            req.set(CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE,
                    stab ? CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE_ON : CaptureRequest.LENS_OPTICAL_STABILIZATION_MODE_OFF);
            req.set(CaptureRequest.FLASH_MODE, torch ? CaptureRequest.FLASH_MODE_TORCH : CaptureRequest.FLASH_MODE_OFF);
            session.setRepeatingRequest(req.build(), null, bg);
        } catch (Exception e) {
            Native.crumb("camera stab error: " + e);
        }
    }

    void setStabilization(boolean on) {
        stab = on;
        if (bg != null) bg.post(this::applyStab);
    }

    void setTorch(boolean on) {
        torch = on;
        if (bg != null) bg.post(this::applyStab);
    }

    void setRotation(int deg) {
        manualRot = ((deg % 360) + 360) % 360;
    }

    private static Range<Integer> pickFps(CameraCharacteristics cc) {
        Range<Integer>[] rs = cc.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        if (rs == null) return null;
        Range<Integer> best = null;
        int bestScore = Integer.MAX_VALUE;
        for (Range<Integer> r : rs) {
            int score = Math.abs(r.getUpper() - 60) * 10 + Math.abs(r.getLower() - 60);
            if (score < bestScore) {
                bestScore = score;
                best = r;
            }
        }
        return best;
    }

    int fps() {
        return fpsRange != null ? fpsRange.getUpper() : 30;
    }

    void stop() {
        running = false;
        try {
            if (session != null) session.close();
        } catch (Exception ignored) {
        }
        try {
            if (device != null) device.close();
        } catch (Exception ignored) {
        }
        if (thread != null) {
            thread.quitSafely();
            try {
                thread.join(2000);
            } catch (InterruptedException ignored) {
            }
        }
        if (reader != null) reader.close();
    }
}
