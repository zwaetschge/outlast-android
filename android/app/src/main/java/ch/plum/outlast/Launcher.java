package ch.plum.outlast;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/** Launcher screen: game data import, resolution & control presets, diagnostics, and launch. */
public class Launcher extends Activity {
    private static final int PICK_FOLDER = 1;
    private static final int EXPORT_LOG = 2;

    static final String PREFS = "outlast";
    static final String PREF_RES_MODE = "res_mode";           // 0=720p, 1=900p, 2=1080p, 3=native, 4=540p
    static final String PREF_ASPECT_MODE = "aspect_mode";     // auto | 4:3 | 16:10 | 16:9 | stretch
    static final String PREF_SKIP_MOVIES = "skip_movies";
    static final String PREF_TOUCH_OVERLAY = "touch_overlay";
    private static final String[] ASPECT_MODES = { "auto", "4:3", "16:10", "16:9", "stretch" };
    private static final int[] ASPECT_LABELS = {
            R.string.aspect_auto, R.string.aspect_4_3, R.string.aspect_16_10, R.string.aspect_16_9, R.string.aspect_stretch
    };

    private TextView status;
    private ProgressBar bar;
    private Button playBtn, importBtn;
    private GameImporter importer;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private volatile String cachedGpuInfo;

    static File importDir(Activity a) { return new File(a.getExternalFilesDir(null), "game"); }
    static File obbDir(Activity a)    { return a.getObbDir(); }
    static File userDir(Activity a)   { return new File(a.getExternalFilesDir(null), "user"); }

    static File gameDir(Activity a) {
        File imp = importDir(a);
        if (GameImporter.installed(imp)) return imp;
        File obb = obbDir(a);
        if (obb != null && GameImporter.installed(obb)) return obb;
        return imp;
    }

    private int dp(int v) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    @Override protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (!isTaskRoot() && Intent.ACTION_MAIN.equals(getIntent().getAction())
                && getIntent().hasCategory(Intent.CATEGORY_LAUNCHER)) {
            finish();
            return;
        }
        importDir(this).mkdirs();
        userDir(this).mkdirs();

        SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(28), dp(22), dp(28), dp(28));
        col.setBackgroundColor(Color.rgb(12, 18, 14));

        TextView title = new TextView(this);
        title.setText(R.string.app_name);
        title.setTextColor(Color.rgb(142, 255, 130));
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 32);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        col.addView(title);

        TextView sub = new TextView(this);
        sub.setText(getString(R.string.launcher_subtitle, BuildConfig.VERSION_NAME));
        sub.setTextColor(Color.rgb(160, 195, 165));
        sub.setPadding(0, 0, 0, dp(14));
        col.addView(sub);

        ImageView plumLogo = new ImageView(this);
        plumLogo.setImageResource(R.drawable.plum_productions_logo);
        plumLogo.setAdjustViewBounds(true);
        plumLogo.setScaleType(ImageView.ScaleType.FIT_CENTER);
        plumLogo.setContentDescription(getString(R.string.cd_plum_logo));
        plumLogo.setOnClickListener(v -> {
            try { startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse("https://github.com/zwaetschge"))); }
            catch (Exception ignored) { }
        });
        LinearLayout.LayoutParams logoLp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(180));
        logoLp.gravity = Gravity.CENTER_HORIZONTAL;
        logoLp.bottomMargin = dp(12);
        col.addView(plumLogo, logoLp);

        status = new TextView(this);
        status.setTextColor(Color.rgb(225, 238, 228));
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        status.setPadding(0, 0, 0, dp(8));
        col.addView(status);

        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setVisibility(View.GONE);
        col.addView(bar, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(14)));

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(8), 0, 0);
        playBtn = new Button(this);
        playBtn.setText(R.string.btn_play);
        playBtn.setOnClickListener(v -> startGame());
        importBtn = new Button(this);
        importBtn.setText(R.string.btn_import);
        importBtn.setOnClickListener(v -> onImportClick());
        row.addView(playBtn);
        row.addView(importBtn);
        col.addView(row);

        // --- Render Resolution & Aspect Ratio ---
        col.addView(sectionHeader(R.string.section_graphics));
        RadioGroup resGroup = new RadioGroup(this);
        resGroup.setOrientation(LinearLayout.VERTICAL);
        int[] resLabels = { R.string.res_perf, R.string.res_std, R.string.res_high, R.string.res_native, R.string.res_540p };
        int curMode = prefs.getInt(PREF_RES_MODE, 0);
        for (int i = 0; i < resLabels.length; i++) {
            RadioButton rb = new RadioButton(this);
            rb.setId(2000 + i);
            rb.setText(resLabels[i]);
            rb.setTextColor(Color.rgb(218, 232, 220));
            rb.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
            resGroup.addView(rb);
        }
        resGroup.check(2000 + Math.max(0, Math.min(resLabels.length - 1, curMode)));
        resGroup.setOnCheckedChangeListener((g, id) ->
                prefs.edit().putInt(PREF_RES_MODE, Math.max(0, Math.min(resLabels.length - 1, id - 2000))).apply());
        col.addView(resGroup);

        Button aspectBtn = new Button(this);
        Runnable refreshAspect = () -> {
            String cur = prefs.getString(PREF_ASPECT_MODE, "auto");
            int idx = 0;
            for (int i = 0; i < ASPECT_MODES.length; i++) if (ASPECT_MODES[i].equals(cur)) { idx = i; break; }
            aspectBtn.setText(getString(R.string.btn_aspect, getString(ASPECT_LABELS[idx])));
        };
        refreshAspect.run();
        aspectBtn.setOnClickListener(v -> {
            String cur = prefs.getString(PREF_ASPECT_MODE, "auto");
            int idx = 0;
            for (int i = 0; i < ASPECT_MODES.length; i++) if (ASPECT_MODES[i].equals(cur)) { idx = i; break; }
            prefs.edit().putString(PREF_ASPECT_MODE, ASPECT_MODES[(idx + 1) % ASPECT_MODES.length]).apply();
            refreshAspect.run();
        });
        col.addView(aspectBtn);

        // --- Options ---
        col.addView(sectionHeader(R.string.section_options));
        CheckBox skipMovies = new CheckBox(this);
        skipMovies.setText(R.string.opt_skip_movies);
        skipMovies.setTextColor(Color.rgb(218, 232, 220));
        skipMovies.setChecked(prefs.getBoolean(PREF_SKIP_MOVIES, false));
        skipMovies.setOnCheckedChangeListener((v, ch) -> prefs.edit().putBoolean(PREF_SKIP_MOVIES, ch).apply());
        col.addView(skipMovies);

        CheckBox touchCb = new CheckBox(this);
        touchCb.setText(R.string.opt_touch_controls);
        touchCb.setTextColor(Color.rgb(218, 232, 220));
        touchCb.setChecked(prefs.getBoolean(PREF_TOUCH_OVERLAY, true));
        touchCb.setOnCheckedChangeListener((v, ch) -> prefs.edit().putBoolean(PREF_TOUCH_OVERLAY, ch).apply());
        col.addView(touchCb);

        // --- Diagnostics ---
        col.addView(sectionHeader(R.string.section_diagnostics));
        LinearLayout diagRow = new LinearLayout(this);
        diagRow.setOrientation(LinearLayout.HORIZONTAL);
        Button copyLogBtn = new Button(this);
        copyLogBtn.setText(R.string.btn_copy_log);
        copyLogBtn.setOnClickListener(v -> onCopyLogClick());
        Button exportLogBtn = new Button(this);
        exportLogBtn.setText(R.string.btn_export_log);
        exportLogBtn.setOnClickListener(v -> onExportLogClick());
        diagRow.addView(copyLogBtn);
        diagRow.addView(exportLogBtn);
        col.addView(diagRow);

        TextView pathHint = new TextView(this);
        pathHint.setText(getString(R.string.hint_path, importDir(this).getAbsolutePath()));
        pathHint.setTextColor(Color.rgb(130, 155, 136));
        pathHint.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        pathHint.setPadding(0, dp(14), 0, dp(4));
        col.addView(pathHint);

        TextView ctrlHint = new TextView(this);
        ctrlHint.setText(R.string.hint_controls);
        ctrlHint.setTextColor(Color.rgb(130, 155, 136));
        ctrlHint.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        col.addView(ctrlHint);

        ScrollView sv = new ScrollView(this);
        sv.setBackgroundColor(Color.rgb(12, 18, 14));
        sv.addView(col);
        setContentView(sv);
        refreshState();
    }

    private TextView sectionHeader(int resId) {
        TextView tv = new TextView(this);
        tv.setText(resId);
        tv.setTextColor(Color.rgb(142, 255, 130));
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setPadding(0, dp(16), 0, dp(6));
        return tv;
    }

    @Override protected void onResume() {
        super.onResume();
        if (importer == null) refreshState();
    }

    private void refreshState() {
        File gd = gameDir(this);
        boolean ok = GameImporter.installed(gd);
        playBtn.setEnabled(ok);
        status.setText(ok
                ? getString(R.string.status_ready, gd.getAbsolutePath())
                : getString(R.string.status_missing));
    }

    private void onImportClick() {
        if (importer != null) {
            importer.cancel();
            return;
        }
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        startActivityForResult(i, PICK_FOLDER);
    }

    private void onCopyLogClick() {
        new Thread(() -> {
            String text = buildDiagnosticLog(false);
            int kb = Math.max(1, (text.getBytes(StandardCharsets.UTF_8).length + 1023) / 1024);
            ui.post(() -> {
                ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
                if (cm != null) {
                    cm.setPrimaryClip(ClipData.newPlainText("Outlast Diagnostic Log", text));
                }
                String msg = getString(R.string.log_copied, kb);
                status.setText(msg);
                Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
            });
        }, "outlast-copy-log").start();
    }

    private void onExportLogClick() {
        String ts = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, "outlast-log-" + ts + ".txt");
        startActivityForResult(i, EXPORT_LOG);
    }

    private void exportLogToUri(Uri uri) {
        new Thread(() -> {
            try {
                String text = buildDiagnosticLog(true);
                byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
                try (OutputStream os = getContentResolver().openOutputStream(uri, "wt")) {
                    if (os == null) throw new java.io.IOException("openOutputStream returned null");
                    os.write(bytes);
                    os.flush();
                }
                int kb = Math.max(1, (bytes.length + 1023) / 1024);
                ui.post(() -> {
                    String msg = getString(R.string.log_exported, kb);
                    status.setText(msg);
                    Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
                });
            } catch (Exception e) {
                String err = e.getMessage() != null ? e.getMessage() : e.getClass().getSimpleName();
                ui.post(() -> {
                    String msg = getString(R.string.log_export_failed, err);
                    status.setText(msg);
                    Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
                });
            }
        }, "outlast-export-log").start();
    }

    private boolean hasBundledAot() {
        try {
            String[] list = getAssets().list("aot");
            if (list != null) {
                for (String name : list) {
                    if (name.endsWith(".bin")) return true;
                }
            }
        } catch (Exception ignored) {
        }
        return false;
    }

    private String probeGpuInfo() {
        if (cachedGpuInfo != null) return cachedGpuInfo;
        String info = null;
        EGLDisplay dpy = EGL14.EGL_NO_DISPLAY;
        EGLContext ctx = EGL14.EGL_NO_CONTEXT;
        EGLSurface surf = EGL14.EGL_NO_SURFACE;
        try {
            dpy = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
            int[] ver = new int[2];
            if (dpy != EGL14.EGL_NO_DISPLAY && EGL14.eglInitialize(dpy, ver, 0, ver, 1)) {
                int[] cfgAttr = {
                        EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                        EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT,
                        EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8,
                        EGL14.EGL_NONE
                };
                EGLConfig[] cfgs = new EGLConfig[1];
                int[] n = new int[1];
                if (EGL14.eglChooseConfig(dpy, cfgAttr, 0, cfgs, 0, 1, n, 0) && n[0] > 0) {
                    int[] ctxAttr = { EGL14.EGL_CONTEXT_CLIENT_VERSION, 3, EGL14.EGL_NONE };
                    ctx = EGL14.eglCreateContext(dpy, cfgs[0], EGL14.EGL_NO_CONTEXT, ctxAttr, 0);
                    if (ctx == EGL14.EGL_NO_CONTEXT) {
                        int[] ctx2 = { EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE };
                        ctx = EGL14.eglCreateContext(dpy, cfgs[0], EGL14.EGL_NO_CONTEXT, ctx2, 0);
                    }
                    int[] surfAttr = { EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE };
                    surf = EGL14.eglCreatePbufferSurface(dpy, cfgs[0], surfAttr, 0);
                    if (ctx != EGL14.EGL_NO_CONTEXT && surf != EGL14.EGL_NO_SURFACE
                            && EGL14.eglMakeCurrent(dpy, surf, surf, ctx)) {
                        String renderer = GLES20.glGetString(GLES20.GL_RENDERER);
                        String version = GLES20.glGetString(GLES20.GL_VERSION);
                        if (renderer != null && !renderer.isEmpty()) {
                            info = renderer + (version != null && !version.isEmpty() ? " (" + version + ")" : "");
                        }
                        EGL14.eglMakeCurrent(dpy, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
                    }
                }
            }
        } catch (Throwable ignored) {
        } finally {
            if (dpy != EGL14.EGL_NO_DISPLAY) {
                if (surf != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(dpy, surf);
                if (ctx != EGL14.EGL_NO_CONTEXT) EGL14.eglDestroyContext(dpy, ctx);
                EGL14.eglTerminate(dpy);
            }
        }
        if (info == null) info = "OpenGL ES 3.2 (unknown renderer)";
        cachedGpuInfo = info;
        return info;
    }

    private String buildDiagnosticLog(boolean fullForExport) {
        SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        int resMode = prefs.getInt(PREF_RES_MODE, 0);
        String resStr = resMode == 2 ? "1920x1080 (High)"
                : resMode == 1 ? "1600x900 (Standard)"
                : "1280x720 (Performance)";
        boolean skipMovies = prefs.getBoolean(PREF_SKIP_MOVIES, false);
        boolean touchOverlay = prefs.getBoolean(PREF_TOUCH_OVERLAY, true);

        File udir = userDir(this);
        File cacheDir = new File(udir, "jit_cache");
        long cacheBytes = 0;
        int cacheFiles = 0;
        File[] cfs = cacheDir.listFiles();
        if (cfs != null) {
            for (File f : cfs) {
                if (f.isFile()) {
                    cacheFiles++;
                    cacheBytes += f.length();
                }
            }
        }
        String modeStr = hasBundledAot() ? "AOT+Lazy" : "Lazy-JIT";
        String abis = Build.SUPPORTED_ABIS != null ? String.join(",", Build.SUPPORTED_ABIS) : "unknown";
        boolean ready = GameImporter.installed(gameDir(this));

        StringBuilder sb = new StringBuilder(65536);
        sb.append("=== Outlast Android Diagnostics ===\n");
        sb.append(String.format(Locale.US, "APK: v%s (code %d, mode=%s, cache=oljit-v1)\n",
                BuildConfig.VERSION_NAME, BuildConfig.VERSION_CODE, modeStr));
        sb.append(String.format(Locale.US, "Device: %s %s (%s/%s) | Android %s (API %d) | ABIs: %s\n",
                Build.MANUFACTURER, Build.MODEL, Build.HARDWARE, Build.BOARD,
                Build.VERSION.RELEASE, Build.VERSION.SDK_INT, abis));
        sb.append("GPU: ").append(probeGpuInfo()).append('\n');
        sb.append(String.format(Locale.US, "Settings: resolution=%s, skipMovies=%s, touchOverlay=%s, gameData=%s\n",
                resStr, skipMovies ? "on" : "off", touchOverlay ? "on" : "off", ready ? "ready" : "missing"));
        sb.append(String.format(Locale.US, "JIT Cache: %d file(s), %.1f MB\n\n",
                cacheFiles, cacheBytes / (1024.0 * 1024.0)));

        File runtimeLog = new File(udir, "runtime.log");
        sb.append("=== runtime.log ===\n");
        if (runtimeLog.isFile() && runtimeLog.length() > 0) {
            long maxBytes = fullForExport ? (4L * 1024L * 1024L) : (256L * 1024L);
            String raw = readTailUtf8(runtimeLog, maxBytes);
            sb.append(filterTeardownSpam(raw));
            if (sb.charAt(sb.length() - 1) != '\n') sb.append('\n');
        } else {
            sb.append(getString(R.string.log_empty)).append('\n');
        }

        sb.append("\n=== logcat (recent) ===\n");
        sb.append(readLogcatExcerpt(fullForExport ? 200 : 80));
        return sb.toString();
    }

    private static String readTailUtf8(File file, long maxBytes) {
        try (RandomAccessFile raf = new RandomAccessFile(file, "r")) {
            long len = raf.length();
            long start = Math.max(0L, len - maxBytes);
            int toRead = (int) (len - start);
            byte[] buf = new byte[toRead];
            raf.seek(start);
            raf.readFully(buf);
            String s = new String(buf, StandardCharsets.UTF_8);
            if (start > 0) {
                int nl = s.indexOf('\n');
                if (nl >= 0 && nl + 1 < s.length()) s = s.substring(nl + 1);
                return "[... truncated first " + (start / 1024) + " KB ...]\n" + s;
            }
            return s;
        } catch (Exception e) {
            return "[error reading runtime.log: " + e.getMessage() + "]\n";
        }
    }

    private static String filterTeardownSpam(String raw) {
        String[] lines = raw.split("\n", -1);
        StringBuilder out = new StringBuilder(raw.length());
        String prev = null;
        int repeat = 0;
        for (String line : lines) {
            boolean teardownNoise = line.contains("VirtualFree")
                    || line.contains("DeleteCriticalSection")
                    || line.contains("munmap")
                    || line.contains("pthread_mutex_destroy");
            if (teardownNoise && line.equals(prev)) {
                repeat++;
                continue;
            }
            if (repeat > 0) {
                out.append("[... collapsed ").append(repeat).append(" repeated teardown line(s) ...]\n");
                repeat = 0;
            }
            out.append(line).append('\n');
            prev = line;
        }
        if (repeat > 0) {
            out.append("[... collapsed ").append(repeat).append(" repeated teardown line(s) ...]\n");
        }
        return out.toString();
    }

    private static String readLogcatExcerpt(int maxLines) {
        Process p = null;
        try {
            p = new ProcessBuilder(
                    "logcat", "-d", "-v", "time", "-t", String.valueOf(maxLines),
                    "outlast:V", "Outlast:V", "SDL:V", "SDL/APP:V", "AndroidRuntime:E", "libc:F", "DEBUG:V", "*:S"
            ).redirectErrorStream(true).start();
            StringBuilder out = new StringBuilder(8192);
            try (BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                int count = 0;
                while ((line = br.readLine()) != null && count < maxLines + 20) {
                    out.append(line).append('\n');
                    count++;
                }
            }
            p.waitFor();
            return out.length() > 0 ? out.toString() : "(no matching logcat lines)\n";
        } catch (Exception e) {
            return "(logcat unavailable: " + e.getMessage() + ")\n";
        } finally {
            if (p != null) p.destroy();
        }
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (res != RESULT_OK || data == null || data.getData() == null) return;
        if (req == PICK_FOLDER) {
            startImport(data.getData());
        } else if (req == EXPORT_LOG) {
            exportLogToUri(data.getData());
        }
    }

    private void startImport(Uri tree) {
        playBtn.setEnabled(false);
        importBtn.setText(R.string.btn_cancel);
        bar.setProgress(0);
        bar.setVisibility(View.VISIBLE);
        importer = new GameImporter(this, importDir(this), (label, done, total, bps) ->
                ui.post(() -> {
                    int pct = (int) Math.min(100L, (done * 100L) / Math.max(1L, total));
                    bar.setProgress((int) Math.min(1000L, (done * 1000L) / Math.max(1L, total)));
                    status.setText(getString(R.string.import_progress, label, pct, bps / 1e6));
                }));
        new Thread(() -> {
            GameImporter.Result r = importer.importTree(tree);
            ui.post(() -> {
                importer = null;
                bar.setVisibility(View.GONE);
                importBtn.setText(R.string.btn_import);
                status.setText(r.message);
                playBtn.setEnabled(GameImporter.installed(gameDir(this)));
            });
        }, "outlast-import").start();
    }

    private void startGame() {
        SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        Intent i = new Intent(this, OutlastActivity.class);
        i.putExtra(PREF_RES_MODE, prefs.getInt(PREF_RES_MODE, 0));
        i.putExtra(PREF_ASPECT_MODE, prefs.getString(PREF_ASPECT_MODE, "auto"));
        i.putExtra(PREF_SKIP_MOVIES, prefs.getBoolean(PREF_SKIP_MOVIES, false));
        i.putExtra(PREF_TOUCH_OVERLAY, prefs.getBoolean(PREF_TOUCH_OVERLAY, true));
        startActivity(i);
    }
}
