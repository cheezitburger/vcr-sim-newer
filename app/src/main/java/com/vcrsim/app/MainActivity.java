package com.vcrsim.app;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.app.DatePickerDialog;
import android.app.TimePickerDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.ContentValues;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.MediaStore;
import android.provider.OpenableColumns;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Calendar;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.TreeMap;

public class MainActivity extends Activity {
    static final class Tw {
        final String label, key;
        final double lo, hi;
        final String[] opts;

        Tw(String label, String key, double lo, double hi, String... opts) {
            this.label = label;
            this.key = key;
            this.lo = lo;
            this.hi = hi;
            this.opts = opts;
        }

        int steps() {
            return opts.length > 1 ? opts.length - 1 : 1000;
        }

        int pos(double v) {
            return (int) Math.round(steps() * (Math.max(lo, Math.min(hi, v)) - lo) / (hi - lo));
        }

        double at(int i) {
            return lo + (hi - lo) * i / steps();
        }

        double fit(double v) {
            return opts.length > 1 ? at(pos(v)) : Math.max(lo, Math.min(hi, v));
        }

        String show(double v) {
            return opts.length > 1 ? opts[pos(v)] : fmt(v);
        }
    }

    static final class Cfg {
        boolean camera, fit, stab, torch;
        Uri video, over;
        int gen, rot;
        Map<String, Double> vals;
    }

    static final Tw[] TAPE = {new Tw("snow", "head_noise", 0, 0.12), new Tw("tracking", "track", -0.7, 0.7),
            new Tw("head switch", "hs_pos", 0, 45), new Tw("switch gap", "hs_gap", 0, 900), new Tw("switch skew", "hs_skew", 0, 150),
            new Tw("head wear", "wear", 0, 1), new Tw("dropouts", "drop_rate", 0, 12), new Tw("jitter", "jitter", 0, 2),
            new Tw("chroma noise", "chroma_noise", 0, 14), new Tw("colour bleed", "cbleed", 0, 1), new Tw("colour shift", "cdelay", -30, 60), new Tw("sharpness", "sharp", 0, 3),
            new Tw("tape speed", "tape_speed", 0, 2, "SP", "LP", "EP"), new Tw("deck heads", "heads", 2, 4, "2", "4")};
    static final Tw[] VCR = {new Tw("comp threshold", "doc", 0, 0.6), new Tw("comp reach", "doc_max", 0, 40),
            new Tw("lost level", "snow", 0, 260), new Tw("smear bend", "sm_bend", 0, 3), new Tw("smear trail", "sm_trail", 0, 3),
            new Tw("noise canceller", "nr", 0, 14), new Tw("luma bandwidth", "luma_mhz", 1, 3.4), new Tw("sync lock", "afc", 0.01, 0.25),
            new Tw("colour killer", "kill", 0, 12), new Tw("azimuth leak", "adj", 0, 0.5), new Tw("head mismatch", "hmatch", 0, 0.5),
            new Tw("dirty head", "clog", 0, 1), new Tw("nonlinear emphasis", "nlemph", 0, 1.5),
            new Tw("hq noise reducer", "ynr", 0, 10), new Tw("auto tracking", "autotrack", 0, 1, "off", "on")};
    static final Tw[] VCR2 = {new Tw("smear snow", "sm_snow", 0, 1), new Tw("smear size", "sm_size", 0.3, 6), new Tw("smear white", "sm_white", 0, 2),
            new Tw("chroma snow", "csnow", 0, 1), new Tw("rf level", "rf", 0.1, 1.5), new Tw("tbc", "tbc", 0, 1),
            new Tw("crease white", "cr_white", 0, 1), new Tw("crease snow", "cr_snow", 0, 1), new Tw("crease size", "cr_size", 0.3, 6),
            new Tw("contrast", "v_con", 0, 2.5), new Tw("brightness", "v_bri", -0.5, 0.5), new Tw("saturation", "v_sat", 0, 3), new Tw("tv tint", "v_tint", -45, 45),
            new Tw("snow grain", "sn_grain", 0, 1), new Tw("composite input", "comp_in", 0, 1, "off", "on"),
            new Tw("tv decoder", "tv_dec", 0, 2, "s-video", "notch", "comb")};
    static final Tw[] SND = {new Tw("damage rip", "a_rip", 0, 1), new Tw("hiss", "a_hiss", 0, 5), new Tw("wow & flutter", "a_wow", 0, 8),
            new Tw("muffle", "a_muffle", 0, 1), new Tw("saturation", "a_drive", 0.3, 5)};
    static final String[] PANEL_NAMES = {"tape", "vcr", "deck options 2", "sound"};
    static final Tw[][] PANELS = {TAPE, VCR, VCR2, SND};

    static final Tw[][] CREASES = new Tw[5][];

    static {
        for (int i = 0; i < 5; i++) {
            String k = "pc" + (i + 1);
            CREASES[i] = new Tw[]{new Tw("amount", k, 0, 1), new Tw("position (top to bottom)", k + "_y", 0, 1),
                    new Tw("size", k + "_size", 0.3, 6), new Tw("white", k + "_white", 0, 1), new Tw("snow", k + "_snow", 0, 1),
                    new Tw("movement speed", k + "_speed", 0, 1)};
        }
    }

    static final int REQ_VIDEO = 1, REQ_QR = 4, REQ_OVER = 5;
    static final int BG = 0xFF17181B, CARD = 0xFF222429, FG = 0xFFE8E8E8, DIM = 0xFF9A9DA5, ACCENT = 0xFFD94848;
    static final Object HL = new Object();
    static final Object RESTART = new Object();
    static final String STAR = "★ ";
    static final String DEFAULT_NAME = "default";

    final Handler ui = new Handler(Looper.getMainLooper());
    HandlerThread ctlThread;
    Handler ctl;
    final Map<String, Double> tweaks = new LinkedHashMap<>();
    final Map<String, SeekBar> bars = new LinkedHashMap<>();
    final Map<String, TextView> vals = new LinkedHashMap<>();
    final Map<String, Tw> twByKey = new LinkedHashMap<>();

    final List<String> spinItems = new ArrayList<>();
    ArrayAdapter<String> spinAdapter;
    SharedPreferences store;
    Presets.P first, active;
    int gen = 1;
    boolean mv = false;
    Uri video, over;
    double overSec;
    volatile Take previewTake;
    int mode;
    boolean cameraMode, resumed;

    View chooser, mainView;
    ImageView preview;
    Bitmap bmp;
    TextView status, fileLabel, title, outNote;
    Spinner presetSpin, stampSpin;
    int stampStyle;
    CheckBox cbAudio, cbDeint, cbFit, cbDate, cbLight;
    ProgressBar bar;
    Button runBtn, rotBtn, dateBtn, tweakBtn;
    CamButton recBtn, pauseCam;
    boolean stopping;
    volatile boolean recPaused;
    LinearLayout fileRow, camRow, transport, tweakPanel;
    final LinearLayout[] creaseBox = new LinearLayout[5];
    Button addCrease;
    boolean suppressSpin;
    int camRot;

    volatile long previewHandle;
    volatile boolean previewRunning;
    Thread previewThread;
    VideoDecoder previewDecoder;
    CameraSource cam;
    volatile Renderer renderer;

    final Object recLock = new Object();
    volatile LiveRecorder rec;
    volatile boolean saving;
    volatile float saveFrac;
    volatile String saveStage = "";
    volatile boolean saveAudioStage;
    long saveT0;

    DateStamp stamp;
    long stampBase = System.currentTimeMillis(), stampRun, recStart;
    long stampShown = -1, stampHandle;
    boolean stampDirty = true;

    final Runnable saveTick = new Runnable() {
        @Override
        public void run() {
            if (!saving) return;
            float f = saveAudioStage ? 0.05f + 0.65f * Native.audioProgress() : saveFrac;
            bar.setProgress((int) (f * 1000));
            setStatus(String.format(Locale.US, "saving %.0f%%, %s  (%.0fs)", f * 100, saveStage, (System.nanoTime() - saveT0) / 1e9));
            ui.postDelayed(this, 100);
        }
    };

    final Runnable stampTick = new Runnable() {
        @Override
        public void run() {
            pushStamp();
            ui.postDelayed(this, 100);
        }
    };

    static File crashFile;

    void installCrashLog() {
        crashFile = new File(getFilesDir(), "crash.txt");
        Native.init(crashFile.getAbsolutePath());
        final Thread.UncaughtExceptionHandler prev = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((t, e) -> {
            try (FileOutputStream fo = new FileOutputStream(crashFile)) {
                StringWriter sw = new StringWriter();
                e.printStackTrace(new PrintWriter(sw));
                fo.write(("java crash in thread " + t.getName() + "\n" + sw).getBytes(StandardCharsets.UTF_8));
            } catch (Exception ignored) {
            }
            if (prev != null) prev.uncaughtException(t, e);
        });
    }

    void showLastCrash() {
        if (crashFile == null || !crashFile.exists()) return;
        String txt;
        try (BufferedReader br = new BufferedReader(new InputStreamReader(new java.io.FileInputStream(crashFile), StandardCharsets.UTF_8))) {
            StringBuilder sb = new StringBuilder();
            String line;
            while ((line = br.readLine()) != null) sb.append(line).append('\n');
            txt = sb.toString();
        } catch (Exception e) {
            txt = "could not read crash log: " + e;
        }
        crashFile.delete();
        try {
            Process lp = Runtime.getRuntime().exec(new String[]{"logcat", "-d", "-t", "600", "*:W"});
            StringBuilder lg = new StringBuilder();
            try (BufferedReader br = new BufferedReader(new InputStreamReader(lp.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = br.readLine()) != null)
                    if (line.contains(" F ") || line.contains("JNI DETECTED") || line.contains("Abort message") || line.contains("vcr") || line.contains("MediaCodec") || line.contains("CCodec"))
                        lg.append(line).append('\n');
            }
            String l = lg.toString();
            if (l.length() > 6000) l = l.substring(l.length() - 6000);
            if (!l.isEmpty()) txt += "\nlog:\n" + l;
        } catch (Exception ignored) {
        }
        final String info = "device: " + android.os.Build.MANUFACTURER + " " + android.os.Build.MODEL + ", android " + android.os.Build.VERSION.RELEASE
                + ", abi " + android.os.Build.SUPPORTED_ABIS[0] + "\n\n" + txt;
        TextView tv = new TextView(this);
        tv.setText(info);
        tv.setTextIsSelectable(true);
        tv.setTextSize(11);
        tv.setPadding(dp(14), dp(10), dp(14), dp(10));
        ScrollView sv = new ScrollView(this);
        sv.addView(tv);
        new AlertDialog.Builder(this).setTitle("the app crashed last time").setView(sv)
                .setPositiveButton("copy", (d, w) -> {
                    ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
                    cm.setPrimaryClip(ClipData.newPlainText("vcr crash", info));
                    Toast.makeText(this, "copied", Toast.LENGTH_SHORT).show();
                }).setNegativeButton("close", null).show();
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        installCrashLog();
        ctlThread = new HandlerThread("vcr-ctl");
        ctlThread.start();
        ctl = new Handler(ctlThread.getLooper());
        store = getSharedPreferences("user_presets", MODE_PRIVATE);
        stamp = new DateStamp(this);
        first = Presets.decode("VCR1|default||1|" + Native.dpsp());
        for (Tw[] p : PANELS)
            for (Tw t : p) twByKey.put(t.key, t);
        for (Tw[] p : CREASES)
            for (Tw t : p) twByKey.put(t.key, t);
        getWindow().setStatusBarColor(BG);
        getWindow().setNavigationBarColor(BG);
        FrameLayout top = new FrameLayout(this);
        top.setBackgroundColor(BG);
        mainView = buildUi();
        chooser = buildChooser();
        top.addView(mainView);
        top.addView(chooser);
        mainView.setVisibility(View.GONE);
        setContentView(top);
        bmp = Bitmap.createBitmap(Renderer.W, Renderer.H, Bitmap.Config.ARGB_8888);
        bmp.eraseColor(Color.BLACK);
        preview.setImageBitmap(bmp);
        active = first;
        applyPreset(active);
        fillSpinner(DEFAULT_NAME);
        updateDateBtn();
        showLastCrash();
    }

    @Override
    protected void onPause() {
        super.onPause();
        resumed = false;
        ui.removeCallbacks(stampTick);
        if (rec != null) stopRecording();
        else haltPreview(null);
    }

    @Override
    protected void onResume() {
        super.onResume();
        resumed = true;
        ui.removeCallbacks(stampTick);
        ui.post(stampTick);
        restartPreview();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        ctlThread.quitSafely();
    }

    @Override
    public void onBackPressed() {
        if (mode != 0) showChooser();
        else super.onBackPressed();
    }

    int dp(float v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    GradientDrawable round(int color, float r) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(color);
        g.setCornerRadius(dp(r));
        return g;
    }

    TextView text(String s, int size, int color) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(size);
        t.setTextColor(color);
        return t;
    }

    Button button(String s, View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(s);
        b.setAllCaps(false);
        b.setTextColor(FG);
        b.setTextSize(14);
        b.setBackground(round(0xFF33363D, 10));
        b.setOnClickListener(l);
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        b.setPadding(dp(10), dp(8), dp(10), dp(8));
        return b;
    }

    LinearLayout row() {
        LinearLayout r = new LinearLayout(this);
        r.setOrientation(LinearLayout.HORIZONTAL);
        r.setGravity(Gravity.CENTER_VERTICAL);
        return r;
    }

    LinearLayout.LayoutParams lp(int w, int h, float weight) {
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(w, h, weight);
        p.setMargins(dp(3), dp(3), dp(3), dp(3));
        return p;
    }

    CheckBox check(String s, boolean on) {
        CheckBox cb = new CheckBox(this);
        cb.setText(s);
        cb.setTextColor(FG);
        cb.setChecked(on);
        return cb;
    }

    void toast(String s) {
        Toast.makeText(this, s, Toast.LENGTH_SHORT).show();
    }

    View buildChooser() {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackgroundColor(BG);
        c.setPadding(dp(14), dp(14), dp(14), dp(14));
        Button v = button("video input", x -> pickVideo());
        v.setTextSize(26);
        v.setTypeface(Typeface.DEFAULT_BOLD);
        v.setBackground(round(CARD, 22));
        Button k = button("camera input", x -> chooseCamera());
        k.setTextSize(26);
        k.setTypeface(Typeface.DEFAULT_BOLD);
        k.setBackground(round(CARD, 22));
        LinearLayout.LayoutParams a = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1);
        a.setMargins(0, 0, 0, dp(7));
        LinearLayout.LayoutParams b = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1);
        b.setMargins(0, dp(7), 0, 0);
        c.addView(v, a);
        c.addView(k, b);
        return c;
    }

    LinearLayout card(String caption) {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(round(CARD, 14));
        c.setPadding(dp(10), dp(8), dp(10), dp(10));
        LinearLayout.LayoutParams l = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        l.setMargins(0, dp(5), 0, dp(5));
        c.setLayoutParams(l);
        TextView t = text(caption, 11, DIM);
        t.setAllCaps(true);
        t.setLetterSpacing(0.12f);
        t.setPadding(dp(4), 0, 0, dp(4));
        c.addView(t);
        return c;
    }

    View buildUi() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(BG);
        root.setPadding(dp(12), dp(8), dp(12), dp(8));

        LinearLayout tr = row();
        title = text("vcr sim", 20, FG);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setPadding(dp(2), dp(4), dp(4), dp(6));
        tr.addView(title, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        Button home = button("◂ input", v -> showChooser());
        home.setTextSize(12);
        tr.addView(home, lp(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, 0));
        root.addView(tr);

        FrameLayout pf = new FrameLayout(this);
        pf.setBackgroundColor(Color.BLACK);
        preview = new ImageView(this);
        preview.setScaleType(ImageView.ScaleType.FIT_XY);
        pf.addView(preview, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        root.addView(pf, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                (int) ((getResources().getDisplayMetrics().widthPixels - dp(24)) * 3 / 4.0)));

        transport = row();
        transport.setGravity(Gravity.CENTER);
        recBtn = new CamButton(this, CamButton.REC);
        recBtn.setOnClickListener(v -> onRun());
        pauseCam = new CamButton(this, CamButton.PAUSE);
        pauseCam.setOnClickListener(v -> togglePause());
        pauseCam.setEnabled(false);
        LinearLayout.LayoutParams t1 = new LinearLayout.LayoutParams(dp(84), dp(84));
        t1.setMargins(0, dp(10), dp(8), dp(2));
        LinearLayout.LayoutParams t2 = new LinearLayout.LayoutParams(dp(84), dp(84));
        t2.setMargins(dp(8), dp(10), 0, dp(2));
        transport.addView(recBtn, t1);
        transport.addView(pauseCam, t2);
        root.addView(transport);

        status = text("", 13, DIM);
        status.setPadding(dp(4), dp(6), dp(4), dp(2));
        root.addView(status);
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setVisibility(View.GONE);
        root.addView(bar);

        ScrollView sv = new ScrollView(this);
        sv.setVerticalScrollBarEnabled(false);
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        sv.addView(c);
        root.addView(sv, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));

        fileRow = card("video");
        LinearLayout fr = row();
        fr.addView(button("pick video", v -> pickVideo()), lp(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        fileLabel = text("no file", 13, DIM);
        fileLabel.setSingleLine(true);
        fileLabel.setEllipsize(TextUtils.TruncateAt.MIDDLE);
        fr.addView(fileLabel, lp(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.4f));
        fileRow.addView(fr);
        c.addView(fileRow);

        camRow = card("camera");
        LinearLayout cr = row();
        rotBtn = button("rotate ⟳ 0°", v -> {
            if (rec != null) return;
            camRot = (camRot + 90) % 360;
            rotBtn.setText("rotate ⟳ " + camRot + "°");
            CameraSource cs = cam;
            if (cs != null) cs.setRotation(camRot);
        });
        rotBtn.setTextSize(12);
        cr.addView(rotBtn, lp(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        dateBtn = button("", v -> pickDate());
        dateBtn.setTextSize(12);
        cr.addView(dateBtn, lp(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.5f));
        camRow.addView(cr);
        LinearLayout dr = row();
        cbDate = check("date stamp", false);
        cbDate.setOnCheckedChangeListener((v, on) -> stampDirty = true);
        dr.addView(cbDate, lp(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        stampSpin = new Spinner(this);
        ArrayAdapter<String> sa = new ArrayAdapter<String>(this, android.R.layout.simple_spinner_item,
                new String[]{"Timecode 1", "Timecode 2", "Timecode 3"}) {
            @Override
            public View getView(int position, View convertView, ViewGroup parent) {
                TextView t = (TextView) super.getView(position, convertView, parent);
                t.setTextColor(FG);
                return t;
            }
        };
        sa.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        stampSpin.setAdapter(sa);
        stampSpin.setBackground(round(0xFF33363D, 10));
        stampSpin.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                stampStyle = position;
                stampDirty = true;
            }

            @Override
            public void onNothingSelected(AdapterView<?> parent) {
            }
        });
        dr.addView(stampSpin, lp(0, dp(40), 1.2f));
        camRow.addView(dr);
        c.addView(camRow);

        LinearLayout pc = card("preset");
        presetSpin = new Spinner(this);
        spinAdapter = new ArrayAdapter<String>(this, android.R.layout.simple_spinner_item, spinItems) {
            @Override
            public View getView(int position, View convertView, ViewGroup parent) {
                TextView t = (TextView) super.getView(position, convertView, parent);
                t.setTextColor(FG);
                return t;
            }
        };
        spinAdapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        presetSpin.setAdapter(spinAdapter);
        presetSpin.setBackground(round(0xFF33363D, 10));
        presetSpin.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                if (suppressSpin) return;
                pickPreset(position);
            }

            @Override
            public void onNothingSelected(AdapterView<?> parent) {
            }
        });
        pc.addView(presetSpin, lp(ViewGroup.LayoutParams.MATCH_PARENT, dp(44), 0));
        LinearLayout pr = row();
        String[] pn = {"save", "delete", "share qr", "scan qr"};
        View.OnClickListener[] pl = {v -> savePresetDialog(), v -> deletePreset(), v -> showQr(), v -> pickQr()};
        for (int k = 0; k < pn.length; k++) {
            Button pb = button(pn[k], pl[k]);
            pb.setTextSize(12);
            pr.addView(pb, lp(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        }
        pc.addView(pr);
        c.addView(pc);

        LinearLayout gc = card("glitches");
        String[][] evs = {{"smear", "smear"}, {"crease", "crease"}, {"dropouts", "dropouts"}, {"mistrack", "mistrack"},
                {"track −", "track-"}, {"track +", "track+"}, {"record over", "over"}};
        LinearLayout er = row();
        int n = 0;
        for (String[] e : evs) {
            final String k = e[1];
            er.addView(button(e[0], v -> {
                if (k.equals("over") && !cameraMode) pickOver();
                else sendEvent(k);
            }), lp(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
            if (++n % 3 == 0) {
                gc.addView(er);
                er = row();
            }
        }
        if (er.getChildCount() > 0) gc.addView(er);
        c.addView(gc);

        LinearLayout pcc = card("permanent creases");
        for (int i = 0; i < 5; i++) {
            final int idx = i;
            LinearLayout box = new LinearLayout(this);
            box.setOrientation(LinearLayout.VERTICAL);
            box.setPadding(dp(4), dp(4), dp(4), dp(8));
            LinearLayout hr = row();
            TextView ht = text("crease " + (i + 1), 15, ACCENT);
            ht.setTypeface(Typeface.DEFAULT_BOLD);
            hr.addView(ht, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
            Button rm = button("remove", v -> {
                setTweak(CREASES[idx][0].key, 0);
                refreshCreases();
            });
            rm.setTextSize(12);
            hr.addView(rm, lp(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, 0));
            box.addView(hr);
            for (Tw t : CREASES[i]) addSlider(box, t);
            box.setVisibility(View.GONE);
            creaseBox[i] = box;
            pcc.addView(box);
        }
        addCrease = button("+ add crease", v -> {
            for (int i = 0; i < 5; i++) {
                if (creaseBox[i].getVisibility() == View.VISIBLE) continue;
                setTweak(CREASES[i][0].key, 0.6);
                showValue(CREASES[i][0].key, 0.6);
                refreshCreases();
                return;
            }
        });
        pcc.addView(addCrease, lp(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, 0));
        c.addView(pcc);

        LinearLayout oc = card("output");
        cbAudio = check("vcr audio", true);
        cbDeint = check("deinterlace (59.94 fps)", true);
        cbFit = check("keep aspect ratio", false);
        cbFit.setOnCheckedChangeListener((v, on) -> restartPreview());
        oc.addView(cbAudio);
        oc.addView(cbDeint);
        oc.addView(cbFit);
        c.addView(oc);

        tweakBtn = button("tweaks ▸", v -> {
            boolean open = tweakPanel.getVisibility() != View.VISIBLE;
            tweakPanel.setVisibility(open ? View.VISIBLE : View.GONE);
            tweakBtn.setText(open ? "tweaks ▾" : "tweaks ▸");
        });
        LinearLayout.LayoutParams tl = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tl.setMargins(0, dp(5), 0, dp(5));
        c.addView(tweakBtn, tl);
        tweakPanel = buildPanel();
        tweakPanel.setVisibility(View.GONE);
        c.addView(tweakPanel);

        runBtn = button("RUN IT!", v -> onRun());
        runBtn.setOnLongClickListener(v -> {
            mv = !mv;
            Native.setMacrovision(mv);
            title.setText(mv ? "vcr sim  [macrovision]" : "vcr sim");
            setStatus("macrovision " + (mv ? "on" : "off"));
            restartPreview();
            return true;
        });
        runBtn.setTextSize(20);
        runBtn.setTypeface(Typeface.DEFAULT_BOLD);
        runBtn.setBackground(round(ACCENT, 14));
        runBtn.setTextColor(Color.WHITE);
        LinearLayout.LayoutParams rp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(60));
        rp.setMargins(0, dp(8), 0, dp(4));
        c.addView(runBtn, rp);
        cbLight = check("light", false);
        cbLight.setOnCheckedChangeListener((v, on) -> {
            CameraSource cs = cam;
            if (cs != null) cs.setTorch(on);
        });
        c.addView(cbLight);
        outNote = text("saves to Movies/vcr_sim", 12, DIM);
        outNote.setPadding(dp(4), dp(2), 0, dp(10));
        c.addView(outNote);
        return root;
    }

    void updateTransport() {
        boolean on = rec != null;
        recBtn.setLatched(on && !recPaused);
        pauseCam.setLatched(on && recPaused);
        pauseCam.setEnabled(on);
        recBtn.setEnabled(!saving && !stopping);
    }

    LinearLayout buildPanel() {
        LinearLayout p = new LinearLayout(this);
        p.setOrientation(LinearLayout.VERTICAL);
        p.setBackground(round(CARD, 12));
        p.setPadding(dp(12), dp(8), dp(12), dp(8));
        for (int g = 0; g < PANELS.length; g++) {
            TextView head = text(PANEL_NAMES[g], 15, ACCENT);
            head.setTypeface(Typeface.DEFAULT_BOLD);
            head.setPadding(0, dp(g == 0 ? 2 : 14), 0, dp(6));
            p.addView(head);
            for (Tw t : PANELS[g]) addSlider(p, t);
        }
        Button back = button("back to preset", v -> {
            applyPreset(active);
        });
        p.addView(back, lp(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, 0));
        LinearLayout.LayoutParams l = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        l.setMargins(dp(3), dp(6), dp(3), dp(6));
        p.setLayoutParams(l);
        return p;
    }

    void addSlider(LinearLayout p, Tw t) {
        LinearLayout hr = row();
        hr.addView(text(t.label, 14, FG), new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        TextView val = text("", 13, DIM);
        val.setGravity(Gravity.END);
        hr.addView(val, new LinearLayout.LayoutParams(dp(70), ViewGroup.LayoutParams.WRAP_CONTENT));
        p.addView(hr);
        SeekBar sb = new SeekBar(this);
        sb.setMax(t.steps());
        sb.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar s, int prog, boolean fromUser) {
                if (!fromUser) return;
                setTweak(t.key, t.at(prog));
            }

            @Override
            public void onStartTrackingTouch(SeekBar s) {
            }

            @Override
            public void onStopTrackingTouch(SeekBar s) {
            }
        });
        p.addView(sb);
        bars.put(t.key, sb);
        vals.put(t.key, val);
    }

    void refreshCreases() {
        if (addCrease == null) return;
        boolean room = false;
        for (int i = 0; i < 5; i++) {
            boolean on = currentValue(CREASES[i][0].key) > 0;
            creaseBox[i].setVisibility(on ? View.VISIBLE : View.GONE);
            room |= !on;
        }
        addCrease.setEnabled(room);
        addCrease.setAlpha(room ? 1f : 0.4f);
    }

    static String fmt(double v) {
        if (Math.abs(v) >= 100) return String.format(Locale.US, "%.0f", v);
        if (Math.abs(v) >= 10) return String.format(Locale.US, "%.1f", v);
        return String.format(Locale.US, "%.3g", v);
    }

    void showValue(String key, double v) {
        Tw t = twByKey.get(key);
        SeekBar sb = bars.get(key);
        TextView tv = vals.get(key);
        if (t == null || sb == null) return;
        sb.setProgress(t.pos(v));
        tv.setText(t.show(v));
    }

    void resetTweaks() {
        tweaks.clear();
        for (Tw t : twByKey.values()) showValue(t.key, Native.baseValue(t.key));
        refreshCreases();
    }

    double currentValue(String key) {
        Double v = tweaks.get(key);
        if (v == null && cameraMode && key.equals("comp_in")) return 0;
        return v != null ? v : Native.baseValue(key);
    }

    Map<String, Double> allValues() {
        Map<String, Double> m = new LinkedHashMap<>();
        for (Tw t : twByKey.values()) m.put(t.key, currentValue(t.key));
        return m;
    }

    interface HandleUse {
        void use(long h);
    }

    void withHandle(HandleUse u) {
        synchronized (HL) {
            Renderer r = renderer;
            long h = r != null ? r.handle : previewRunning ? previewHandle : 0;
            if (h != 0) u.use(h);
        }
    }

    void setTweak(String key, double v) {
        Tw t = twByKey.get(key);
        if (t != null) v = t.fit(v);
        tweaks.put(key, v);
        TextView tv = vals.get(key);
        if (tv != null) tv.setText(t != null ? t.show(v) : fmt(v));
        final double vv = v;
        withHandle(h -> Native.setParam(h, key, vv));
    }

    void applyAllTweaks() {
        final Map<String, Double> m = allValues();
        withHandle(h -> {
            for (Map.Entry<String, Double> e : m.entrySet()) Native.setParam(h, e.getKey(), e.getValue());
        });
    }

    void sendEvent(String kind) {
        withHandle(h -> Native.event(h, kind));
    }

    void setStatus(String s) {
        status.setText(s);
    }

    void fillSpinner(String select) {
        spinItems.clear();
        spinItems.add(DEFAULT_NAME);
        for (String k : new TreeMap<String, Object>(store.getAll()).keySet()) spinItems.add(STAR + k);
        spinAdapter.notifyDataSetChanged();
        int idx = select != null ? spinItems.indexOf(select) : -1;
        if (idx < 0) idx = 0;
        suppressSpin = true;
        presetSpin.setSelection(idx);
        ui.post(() -> suppressSpin = false);
    }

    void pickPreset(int position) {
        if (position < 0 || position >= spinItems.size()) return;
        String item = spinItems.get(position);
        Presets.P p = item.equals(DEFAULT_NAME) ? first : Presets.decode(store.getString(item.substring(STAR.length()), null));
        if (p == null) return;
        active = p;
        applyPreset(p);
    }

    void applyPreset(Presets.P p) {
        gen = 1;
        resetTweaks();
        for (Map.Entry<String, Double> e : p.vals.entrySet()) {
            Tw t = twByKey.get(e.getKey());
            if (t == null) continue;
            double v = t.fit(e.getValue());
            tweaks.put(t.key, v);
            showValue(t.key, v);
        }
        refreshCreases();
        restartPreview();
    }

    Presets.P currentPreset(String name) {
        Presets.P p = new Presets.P();
        p.name = name;
        p.gen = gen;
        p.vals.putAll(tweaks);
        return p;
    }

    String selectedUserPreset() {
        Object o = presetSpin.getSelectedItem();
        String s = o != null ? o.toString() : "";
        return s.startsWith(STAR) ? s.substring(STAR.length()) : null;
    }

    void savePresetDialog() {
        final EditText et = new EditText(this);
        et.setSingleLine(true);
        String cur = selectedUserPreset();
        et.setText(cur != null ? cur : "my tape");
        et.setSelectAllOnFocus(true);
        FrameLayout wrap = new FrameLayout(this);
        wrap.setPadding(dp(20), dp(8), dp(20), 0);
        wrap.addView(et);
        new AlertDialog.Builder(this).setTitle("save preset as").setView(wrap).setPositiveButton("save", (d, w) -> {
            String name = Presets.clean(et.getText().toString());
            if (name.isEmpty()) return;
            active = currentPreset(name);
            store.edit().putString(name, Presets.encode(active)).apply();
            fillSpinner(STAR + name);
            setStatus("saved preset " + name);
        }).setNegativeButton("cancel", null).show();
    }

    void deletePreset() {
        final String cur = selectedUserPreset();
        if (cur == null) {
            toast("pick one of your ★ presets first");
            return;
        }
        new AlertDialog.Builder(this).setTitle("delete " + cur + "?").setPositiveButton("delete", (d, w) -> {
            store.edit().remove(cur).apply();
            active = first;
            applyPreset(active);
            fillSpinner(DEFAULT_NAME);
            setStatus("deleted preset " + cur);
        }).setNegativeButton("cancel", null).show();
    }

    void showQr() {
        String cur = selectedUserPreset();
        final String name = cur != null ? cur : "vcr preset";
        final Bitmap qr;
        try {
            qr = Presets.qr(Presets.encode(currentPreset(name)), 720);
        } catch (Exception e) {
            toast("couldn't make the qr code: " + e.getMessage());
            return;
        }
        ImageView iv = new ImageView(this);
        iv.setImageBitmap(qr);
        iv.setAdjustViewBounds(true);
        iv.setPadding(dp(16), dp(16), dp(16), dp(4));
        new AlertDialog.Builder(this).setTitle(name).setView(iv).setPositiveButton("share", (d, w) -> shareQr(qr, name))
                .setNegativeButton("close", null).show();
    }

    void shareQr(Bitmap qr, String name) {
        try {
            ContentValues cv = new ContentValues();
            cv.put(MediaStore.Images.Media.DISPLAY_NAME, "vcr_preset_" + System.currentTimeMillis() + ".png");
            cv.put(MediaStore.Images.Media.MIME_TYPE, "image/png");
            cv.put(MediaStore.Images.Media.RELATIVE_PATH, Environment.DIRECTORY_PICTURES + "/vcr_sim");
            Uri u = getContentResolver().insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, cv);
            if (u == null) throw new IllegalStateException("no place to save the picture");
            try (OutputStream os = getContentResolver().openOutputStream(u)) {
                qr.compress(Bitmap.CompressFormat.PNG, 100, os);
            }
            Intent i = new Intent(Intent.ACTION_SEND);
            i.setType("image/png");
            i.putExtra(Intent.EXTRA_STREAM, u);
            i.putExtra(Intent.EXTRA_TEXT, "vcr sim preset: " + name);
            i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            startActivity(Intent.createChooser(i, "share preset"));
        } catch (Exception e) {
            toast("couldn't share: " + e.getMessage());
        }
    }

    void pickQr() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("image/*");
        startActivityForResult(i, REQ_QR);
    }

    void readQr(Uri u) {
        setStatus("reading the qr code…");
        new Thread(() -> {
            String txt = null;
            try {
                BitmapFactory.Options o = new BitmapFactory.Options();
                o.inJustDecodeBounds = true;
                try (InputStream is = getContentResolver().openInputStream(u)) {
                    BitmapFactory.decodeStream(is, null, o);
                }
                int big = Math.max(o.outWidth, o.outHeight);
                for (int ss = Math.max(1, Integer.highestOneBit(Math.max(1, big / 1400))); ss <= 8 && txt == null; ss *= 2) {
                    BitmapFactory.Options d = new BitmapFactory.Options();
                    d.inSampleSize = ss;
                    Bitmap b;
                    try (InputStream is = getContentResolver().openInputStream(u)) {
                        b = BitmapFactory.decodeStream(is, null, d);
                    }
                    if (b == null) break;
                    txt = Presets.scan(b);
                    b.recycle();
                }
            } catch (Throwable ignored) {
            }
            final Presets.P p = Presets.decode(txt);
            ui.post(() -> {
                if (p == null) {
                    setStatus("no vcr sim preset found in that picture");
                    return;
                }
                String name = Presets.clean(p.name);
                if (name.isEmpty()) name = "preset";
                p.name = name;
                store.edit().putString(name, Presets.encode(p)).apply();
                active = p;
                applyPreset(p);
                fillSpinner(STAR + name);
                setStatus("imported preset " + name);
            });
        }, "vcr-qr").start();
    }

    long stampMillis() {
        long run = stampRun;
        if (rec != null && !recPaused) run += SystemClock.elapsedRealtime() - recStart;
        return stampBase + run;
    }

    void updateDateBtn() {
        String[] l = DateStamp.lines(stampMillis());
        dateBtn.setText("set: " + l[0].trim().replaceAll(" +", "/") + " " + l[1].trim());
    }

    void pushStamp() {
        if (!cameraMode) return;
        long h = previewRunning ? previewHandle : 0;
        if (h == 0) return;
        boolean on = cbDate.isChecked();
        long sec = stampMillis() / 1000;
        if (!stampDirty && h == stampHandle && (!on || sec == stampShown)) return;
        if (on) stamp.render(sec * 1000, stampStyle);
        synchronized (HL) {
            if (!previewRunning || previewHandle != h) return;
            if (on) Native.setStamp(h, stamp.px, stamp.x, stamp.y, stamp.w, stamp.h);
            else Native.setStamp(h, null, 0, 0, 0, 0);
        }
        stampDirty = false;
        stampHandle = h;
        stampShown = sec;
        if (rec != null) updateDateBtn();
    }

    void pickDate() {
        if (rec != null) return;
        final Calendar c = Calendar.getInstance();
        c.setTimeInMillis(stampMillis());
        new DatePickerDialog(this, (dv, y, m, d) -> new TimePickerDialog(this, (tv, hh, mm) -> {
            Calendar n = Calendar.getInstance();
            n.set(y, m, d, hh, mm, 0);
            n.set(Calendar.MILLISECOND, 0);
            stampBase = n.getTimeInMillis();
            stampRun = 0;
            stampDirty = true;
            cbDate.setChecked(true);
            updateDateBtn();
        }, c.get(Calendar.HOUR_OF_DAY), c.get(Calendar.MINUTE), true).show(), c.get(Calendar.YEAR), c.get(Calendar.MONTH),
                c.get(Calendar.DAY_OF_MONTH)).show();
    }

    void showChooser() {
        if (renderer != null) {
            toast("stop the render first");
            return;
        }
        if (rec != null) stopRecording();
        mode = 0;
        cameraMode = false;
        haltPreview(null);
        mainView.setVisibility(View.GONE);
        chooser.setVisibility(View.VISIBLE);
    }

    void enter(int m) {
        mode = m;
        cameraMode = m == 2;
        chooser.setVisibility(View.GONE);
        mainView.setVisibility(View.VISIBLE);
        fileRow.setVisibility(cameraMode ? View.GONE : View.VISIBLE);
        cbFit.setVisibility(cameraMode ? View.GONE : View.VISIBLE);
        camRow.setVisibility(cameraMode ? View.VISIBLE : View.GONE);
        transport.setVisibility(cameraMode ? View.VISIBLE : View.GONE);
        cbLight.setVisibility(cameraMode ? View.VISIBLE : View.GONE);
        runBtn.setVisibility(cameraMode ? View.GONE : View.VISIBLE);
        runBtn.setText("RUN IT!");
        updateTransport();
        if (!saving) setStatus(cameraMode ? "starting the camera…" : "loading…");
        stampDirty = true;
        showValue("comp_in", currentValue("comp_in"));
        restartPreview();
    }

    void chooseCamera() {
        boolean cam_ = checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED;
        boolean mic_ = checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
        if (!cam_ || !mic_) {
            requestPermissions(new String[]{Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO}, 7);
            return;
        }
        enter(2);
    }

    @Override
    public void onRequestPermissionsResult(int req, String[] perms, int[] res) {
        super.onRequestPermissionsResult(req, perms, res);
        if (req != 7) return;
        if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) enter(2);
        else toast("camera permission denied");
    }

    void pickVideo() {
        if (renderer != null || rec != null) return;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("video/*");
        startActivityForResult(i, REQ_VIDEO);
    }

    void pickOver() {
        if (mode != 1 || video == null) return;
        Renderer r = renderer;
        if (r != null) {
            r.hold = true;
        } else {
            VideoDecoder d = previewDecoder;
            double[] t = {0};
            withHandle(h -> t[0] = Native.fieldIndex(h) / (2 * Renderer.FPS));
            overSec = d != null && d.durationSec > 0 ? t[0] % d.durationSec : t[0];
        }
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("video/*");
        startActivityForResult(i, REQ_OVER);
    }

    void gotOver(Uri u) {
        Renderer r = renderer;
        if (r != null) {
            if (u != null) r.recordOver(u);
            r.hold = false;
            return;
        }
        over = u;
        toast(u == null ? "nothing taped over" : String.format(Locale.US, "taping over at %d:%02d", (int) overSec / 60, (int) overSec % 60));
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req == REQ_OVER) {
            gotOver(res == RESULT_OK && data != null ? data.getData() : null);
            return;
        }
        if (res != RESULT_OK || data == null || data.getData() == null) return;
        Uri u = data.getData();
        if (req == REQ_VIDEO) {
            try {
                getContentResolver().takePersistableUriPermission(u, Intent.FLAG_GRANT_READ_URI_PERMISSION);
            } catch (Exception ignored) {
            }
            video = u;
            over = null;
            Native.crumb("picked video");
            fileLabel.setText(displayName(u));
            enter(1);
        } else if (req == REQ_QR) {
            readQr(u);
        }
    }

    String displayName(Uri u) {
        try (Cursor c = getContentResolver().query(u, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) return c.getString(0);
        } catch (Exception ignored) {
        }
        return u.getLastPathSegment();
    }

    Cfg snapshot() {
        if (!resumed || mode == 0 || (!cameraMode && video == null)) return null;
        Cfg c = new Cfg();
        c.camera = cameraMode;
        c.video = video;
        c.over = cameraMode ? null : over;
        c.fit = cbFit.isChecked();
        c.stab = false;
        c.torch = cbLight.isChecked();
        c.rot = camRot;
        c.gen = gen;
        c.vals = allValues();
        return c;
    }

    void restartPreview() {
        if (renderer != null || rec != null) return;
        if (saving && cameraMode) return;
        final Cfg c = snapshot();
        ctl.removeCallbacksAndMessages(RESTART);
        ctl.postAtTime(() -> {
            stopPreviewNow(false);
            if (c != null) startPreviewNow(c);
        }, RESTART, SystemClock.uptimeMillis());
    }

    void haltPreview(Runnable after) {
        ctl.removeCallbacksAndMessages(RESTART);
        ctl.post(() -> {
            stopPreviewNow(false);
            if (after != null) ui.post(after);
        });
    }

    void say(String s) {
        ui.post(() -> {
            if (!saving) setStatus(s);
        });
    }

    void startPreviewNow(Cfg c) {
        if (previewRunning) return;
        final long h = Native.create();
        if (c.camera) {
            Native.setLive(h, true);
            cam = new CameraSource(this, h, false, c.stab, this::say);
            cam.setRotation(c.rot);
            cam.setTorch(c.torch);
            try {
                cam.start();
            } catch (Exception e) {
                cam.stop();
                cam = null;
                Native.destroy(h);
                say("can't open the camera: " + e.getMessage());
                return;
            }
        } else {
            try {
                previewDecoder = new VideoDecoder(this, c.video, true, h, c.fit);
            } catch (Exception e) {
                Native.destroy(h);
                say("can't open that video: " + e.getMessage());
                return;
            }
        }
        previewHandle = h;
        previewRunning = true;
        if (previewDecoder != null) previewDecoder.start();
        final boolean live = c.camera;
        final int camFps = cam != null ? cam.fps() : 0;
        previewThread = new Thread(() -> {
            int[][] bufs = {new int[Renderer.W * Renderer.H], new int[Renderer.W * Renderer.H]};
            int bi = 0;
            try {
                android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY);
                Native.crumb("preview: starting engine");
                Native.start(h, c.gen, 1, c.vals);
                for (Map.Entry<String, Double> e : c.vals.entrySet()) Native.setParam(h, e.getKey(), e.getValue());
                Native.crumb("preview: engine started, first frame");
                ui.post(() -> {
                    if (previewHandle != h) return;
                    applyAllTweaks();
                    withHandle(x -> Native.setGen(x, gen));
                    stampDirty = true;
                });
                say(live ? "live  (camera " + camFps + " fps)" : "preview");
                long next = System.nanoTime();
                final long step = (long) (1e9 / Renderer.FPS);
                int shown = 0;
                int blackRun = 0;
                long lastPushed = 0;
                long t0 = System.nanoTime();
                int played = 0;
                while (previewRunning) {
                    if (++played == 45 && c.over != null) {
                        try {
                            previewTake = new Take(this, c.over, true, c.fit, h);
                        } catch (Exception e) {
                            say("can't open that video: " + e.getMessage());
                        }
                    }
                    final int[] px = bufs[bi];
                    bi ^= 1;
                    Native.nextFrame(h, px);
                    if (!previewRunning) break;
                    int dk = 0;
                    for (int j = 0; j < px.length; j += 211) if ((px[j] & 0xF0F0F0) == 0) dk++;
                    blackRun = dk * 211 > px.length * 0.97 ? blackRun + 1 : 0;
                    if (blackRun == 15 || (blackRun > 0 && blackRun % 90 == 0)) {
                        String dg = Native.diag(h);
                        Native.crumb("black: " + dg);
                        say("black: " + dg);
                    }
                    synchronized (recLock) {
                        if (rec != null) rec.addFrame(h);
                    }
                    ui.post(() -> {
                        if (previewHandle != h) return;
                        bmp.setPixels(px, 0, Renderer.W, 0, 0, Renderer.W, Renderer.H);
                        preview.invalidate();
                    });
                    shown++;
                    if (shown % 60 == 0) {
                        final double fps = shown / ((System.nanoTime() - t0) / 1e9);
                        final boolean recNow = rec != null;
                        String extra = "";
                        if (live) {
                            long[] st = Native.liveStats(h);
                            double dt = (System.nanoTime() - t0) / 1e9;
                            extra = String.format(Locale.US, ", camera %.0f fps, %d skips", (st[0] - lastPushed) / dt, st[1]);
                            lastPushed = st[0];
                        }
                        if (blackRun == 0) say(String.format(Locale.US, "%s  (sim %.0f fps%s)", recNow ? (recPaused ? "❚❚ paused" : "● recording") : live ? "live" : "preview", fps, extra));
                        shown = 0;
                        t0 = System.nanoTime();
                    }
                    next += step;
                    long wait = next - System.nanoTime();
                    if (wait > 0) Thread.sleep(wait / 1_000_000, (int) (wait % 1_000_000));
                    else next = System.nanoTime();
                }
            } catch (Throwable t) {
                if (previewRunning) say("preview error: " + t);
            }
        }, "vcr-preview");
        previewThread.start();
    }

    long stopPreviewNow(boolean keepHandle) {
        if (!previewRunning && previewThread == null) return 0;
        previewRunning = false;
        long h = previewHandle;
        if (h != 0) Native.closeSource(h);
        if (previewTake != null) previewTake.close();
        if (previewThread != null) {
            try {
                previewThread.join(4000);
            } catch (InterruptedException ignored) {
            }
        }
        if (previewDecoder != null) previewDecoder.stop();
        if (previewTake != null) previewTake.free();
        previewTake = null;
        if (cam != null) {
            cam.stop();
            cam = null;
        }
        synchronized (HL) {
            previewHandle = 0;
        }
        previewThread = null;
        previewDecoder = null;
        if (h != 0 && !keepHandle) {
            Native.destroy(h);
            return 0;
        }
        return h;
    }

    void startRecording() {
        if (saving) {
            toast("still saving the last one");
            return;
        }
        long h = previewRunning ? previewHandle : 0;
        if (h == 0) {
            setStatus("camera isn't running yet");
            return;
        }
        boolean mic = checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
        LiveRecorder r = new LiveRecorder(new File(getCacheDir(), "vcr_live_tmp.mp4"), cbDeint.isChecked(), Native.fieldIndex(h));
        try {
            r.start(mic);
        } catch (Exception e) {
            setStatus("can't start recording: " + e.getMessage());
            return;
        }
        recStart = SystemClock.elapsedRealtime();
        recPaused = false;
        synchronized (recLock) {
            rec = r;
        }
        updateTransport();
    }

    void togglePause() {
        final LiveRecorder r = rec;
        if (r == null || stopping) return;
        if (!recPaused) {
            withHandle(h -> Native.event(h, "cut"));
            stampRun += SystemClock.elapsedRealtime() - recStart;
            recPaused = true;
            stampDirty = true;
            updateTransport();
            setStatus("❚❚ paused. ❚❚ again to carry on, ● to finish");
            ui.postDelayed(() -> {
                if (rec != r || !recPaused) return;
                synchronized (recLock) {
                    r.pause();
                }
            }, 220);
            return;
        }
        withHandle(h -> Native.event(h, "splice"));
        ui.postDelayed(() -> {
            if (rec != r || !recPaused) return;
            recStart = SystemClock.elapsedRealtime();
            recPaused = false;
            synchronized (recLock) {
                r.resume();
            }
            updateTransport();
        }, 90);
    }

    void endRecording() {
        if (rec == null || stopping) return;
        if (recPaused) {
            stopRecording();
            return;
        }
        stopping = true;
        updateTransport();
        withHandle(h -> Native.event(h, "cut"));
        ui.postDelayed(this::stopRecording, 220);
    }

    void stopRecording() {
        stopping = false;
        final LiveRecorder r;
        synchronized (recLock) {
            r = rec;
            rec = null;
        }
        if (r == null) {
            updateTransport();
            return;
        }
        if (!recPaused) stampRun += SystemClock.elapsedRealtime() - recStart;
        recPaused = false;
        stampDirty = true;
        updateDateBtn();
        final boolean vcrAudio = cbAudio.isChecked();
        saving = true;
        updateTransport();
        saveFrac = 0;
        saveAudioStage = false;
        saveStage = "stopping the camera";
        saveT0 = System.nanoTime();
        bar.setProgress(0);
        bar.setVisibility(View.VISIBLE);
        ui.removeCallbacks(saveTick);
        ui.post(saveTick);
        ctl.removeCallbacksAndMessages(RESTART);
        ctl.post(() -> {
            final long h = stopPreviewNow(true);
            new Thread(() -> saveRecording(r, h, vcrAudio), "vcr-save").start();
        });
    }

    void saveRecording(LiveRecorder r, long h, boolean vcrAudio) {
        String msg;
        File tmp = new File(getCacheDir(), "vcr_live_tmp.mp4");
        try {
            saveStage = "finishing the video";
            float[] pcm = r.stopMic();
            r.finishVideo();
            saveFrac = 0.05f;
            float[] audio = null;
            boolean sim = false;
            if (pcm != null && pcm.length > 4800) {
                if (vcrAudio && h != 0) {
                    sim = true;
                    saveStage = "simulating the audio track";
                    saveAudioStage = true;
                    try {
                        audio = Native.audio(h, pcm, r.fieldStart);
                    } finally {
                        saveAudioStage = false;
                    }
                    if (audio == null) throw new IllegalStateException("audio sim failed");
                } else {
                    audio = pcm;
                }
            }
            final float base = sim ? 0.7f : 0.05f;
            saveFrac = base;
            saveStage = "writing the file";
            Renderer.saveToGallery(this, tmp, audio, null, f -> saveFrac = base + (1 - base) * f);
            msg = "saved to Movies/vcr_sim";
        } catch (Throwable t) {
            msg = "recording failed: " + t;
        } finally {
            tmp.delete();
            if (h != 0) Native.destroy(h);
        }
        final String m = msg;
        ui.post(() -> {
            saving = false;
            ui.removeCallbacks(saveTick);
            bar.setVisibility(View.GONE);
            updateTransport();
            setStatus(m);
            Toast.makeText(this, m, Toast.LENGTH_LONG).show();
            restartPreview();
        });
    }

    void onRun() {
        if (cameraMode) {
            if (rec == null) startRecording();
            else endRecording();
            return;
        }
        if (renderer != null) {
            renderer.cancel();
            setStatus("stopping…");
            return;
        }
        if (saving) {
            toast("still saving the last recording");
            return;
        }
        if (video == null) {
            toast("pick a video first");
            return;
        }
        final Renderer r = new Renderer(this, video, gen, new LinkedHashMap<>(tweaks), cbAudio.isChecked(), cbDeint.isChecked(),
                cbFit.isChecked(), over, overSec);
        renderer = r;
        runBtn.setText("STOP");
        bar.setVisibility(View.VISIBLE);
        bar.setProgress(0);
        setStatus("starting render…");
        haltPreview(() -> new Thread(() -> {
            String msg;
            final long t0 = System.nanoTime();
            final long[] lastUi = {0};
            try {
                Uri out = r.run((stage, frac, argb) -> {
                    long now = System.nanoTime();
                    if (argb == null && frac < 1 && now - lastUi[0] < 80_000_000L) return;
                    lastUi[0] = now;
                    final int[] px = argb != null ? argb.clone() : null;
                    final double el = (now - t0) / 1e9;
                    ui.post(() -> {
                        bar.setProgress((int) (frac * 1000));
                        setStatus(String.format(Locale.US, "%s %.0f%%  (%.0fs)", stage, frac * 100, el));
                        if (px != null) {
                            bmp.setPixels(px, 0, Renderer.W, 0, 0, Renderer.W, Renderer.H);
                            preview.invalidate();
                        }
                    });
                });
                msg = out != null ? String.format(Locale.US, "saved to Movies/vcr_sim (%.0fs)", (System.nanoTime() - t0) / 1e9) : "render stopped";
            } catch (Throwable t) {
                msg = "render failed: " + t;
            }
            final String m = msg;
            ui.post(() -> {
                renderer = null;
                runBtn.setText("RUN IT!");
                bar.setVisibility(View.GONE);
                setStatus(m);
                Toast.makeText(this, m, Toast.LENGTH_LONG).show();
                restartPreview();
            });
        }, "vcr-render").start());
    }
}
