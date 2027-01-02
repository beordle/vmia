package com.vmia.ios;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.hardware.HardwareBuffer;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.BufferedInputStream;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.LinkedBlockingQueue;

public class MainActivity extends Activity implements SurfaceHolder.Callback {
    private static final String PREFS = "vmia_ios_prefs";
    private static final String KEY_BASE_DIR = "base_dir";
    private static boolean ahbJniLoaded = false;

    static {
        try {
            System.loadLibrary("vmia_ahb");
            ahbJniLoaded = true;
        } catch (Throwable ignored) {
        }
    }

    private static native int nativeAhbOpenServer(String path);
    private static native int nativeAhbAccept(int serverFd, HardwareBuffer[] outBufs);
    private static native int nativeAhbWaitSlot(int clientFd);
    private static native void nativeAhbClose(int fd);

    private SurfaceView surfaceView;
    private TextView statusText;
    private Button toggleBtn;
    private LinearLayout hudBar;
    private final Handler uiHandler = new Handler(Looper.getMainLooper());

    private volatile boolean running = false;
    private volatile boolean surfaceReady = false;
    private Process vmiaProcess;
    private Thread renderThread;
    private Thread ahbThread;
    private Thread logThread;
    private Thread pointerThread;
    private volatile boolean ahbActive = false;
    private volatile int ahbServerFd = -1;
    private volatile int ahbClientFd = -1;
    private final HardwareBuffer[] ahbBuffers = new HardwareBuffer[2];
    private final Bitmap[] ahbBitmaps = new Bitmap[2];
    private volatile int ahbLastSlot = -1;
    private final LinkedBlockingQueue<String> pointerQueue = new LinkedBlockingQueue<>(256);
    private boolean touchDown = false;
    private int lastTouchRx = -1;
    private int lastTouchRy = -1;
    private long lastMoveSendMs = 0;

    private String baseDir;
    private final List<String> recentLogs = new ArrayList<>();

    // Framebuffer state (native 1179x2556 3x portrait PPM, or fallback 1280x720 landscape)
    private Bitmap frameBitmap;
    private int[] pixelBuf;
    private byte[] rgbBuf;
    private int frameW = 0;
    private int frameH = 0;
    private long lastFrameMtime = 0;
    private long lastFrameSize = 0;
    private int lastShmSeq = 0;
    private MappedByteBuffer shmMap = null;
    private ByteBuffer shmPixels = null;
    private int shmMapW = 0;
    private int shmMapH = 0;
    private int frameCount = 0;
    private long bootStartMs = 0;

    // Active portrait crop inside frame.ppm (computed dynamically, defaults to 1179x2556 centered in 1280x720)
    private final Rect srcCrop = new Rect(474, 0, 806, 720);
    private final Rect dstRect = new Rect(0, 0, 1, 1);
    private final Paint drawPaint = new Paint(Paint.FILTER_BITMAP_FLAG);

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        SharedPreferences sp = getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        String intentBase = getIntent() != null ? getIntent().getStringExtra("base_dir") : null;
        if (intentBase != null && !intentBase.isEmpty()) {
            baseDir = intentBase;
            sp.edit().putString(KEY_BASE_DIR, baseDir).apply();
        } else {
            baseDir = sp.getString(KEY_BASE_DIR, getFilesDir().getAbsolutePath());
        }

        // Vertical layout: docked compact control bar above unobstructed iOS SurfaceView.
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Color.BLACK);

        hudBar = new LinearLayout(this);
        hudBar.setOrientation(LinearLayout.HORIZONTAL);
        hudBar.setPadding(14, 8, 14, 8);
        hudBar.setBackgroundColor(0xFF141414);
        hudBar.setGravity(Gravity.CENTER_VERTICAL);

        statusText = new TextView(this);
        statusText.setTextColor(Color.WHITE);
        statusText.setTextSize(11f);
        statusText.setSingleLine(true);
        statusText.setText("VMIA iOS | Idle");
        LinearLayout.LayoutParams stLp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        hudBar.addView(statusText, stLp);

        hudBar.addView(makeHudButton("Home", v -> sendHomeGesture()));

        toggleBtn = makeHudButton("Start", v -> {
            if (running) stopVmia();
            else startVmia();
        });
        hudBar.addView(toggleBtn);

        Button snapBtn = makeHudButton("Snap", v -> takeSnapshot());
        snapBtn.setOnLongClickListener(v -> {
            File snap = new File(baseDir, "ios_home.snap");
            new File(baseDir, "ios_home.rgba").delete();
            if (snap.exists() && snap.delete()) {
                setStatus("Deleted ios_home.snap (next Start = cold boot)");
            } else {
                setStatus("No ios_home.snap to delete");
            }
            return true;
        });
        hudBar.addView(snapBtn);

        hudBar.addView(makeHudButton("⋯", v -> showMenuDialog()));

        root.addView(hudBar, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));

        surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        surfaceView.setOnTouchListener((v, ev) -> handleTouch(ev));
        root.addView(surfaceView, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                0,
                1f));

        setContentView(root);
        startPointerWorker();

        // Auto-start if decoupled rootfs is already deployed
        if (new File(baseDir, "ios-full/sbin/launchd_sim").exists()) {
            uiHandler.postDelayed(this::startVmia, 300);
        } else {
            setStatus("Rootfs not found in " + baseDir + "/ios-full (tap Path)");
        }
    }

    private Button makeHudButton(String label, View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(label);
        b.setTextSize(11f);
        b.setAllCaps(false);
        b.setTextColor(Color.WHITE);
        b.setBackgroundColor(0xFF2C2C2E);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        b.setPadding(20, 10, 20, 10);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.leftMargin = 8;
        b.setLayoutParams(lp);
        b.setOnClickListener(l);
        return b;
    }

    private void showMenuDialog() {
        String[] items = new String[] {
            "View VMIA Log",
            "Configure Rootfs Path",
            "Delete Snapshot (Cold Boot Next)",
        };
        new AlertDialog.Builder(this)
                .setTitle("VMIA iOS")
                .setItems(items, (d, which) -> {
                    if (which == 0) {
                        showLogDialog();
                    } else if (which == 1) {
                        showPathDialog();
                    } else if (which == 2) {
                        File snap = new File(baseDir, "ios_home.snap");
                        new File(baseDir, "ios_home.rgba").delete();
                        if (snap.exists() && snap.delete()) {
                            setStatus("Deleted ios_home.snap (next Start = cold boot)");
                        } else {
                            setStatus("No ios_home.snap to delete");
                        }
                    }
                })
                .show();
    }

    private void setStatus(String msg) {
        uiHandler.post(() -> statusText.setText(msg));
    }

    private void appendLog(String line) {
        synchronized (recentLogs) {
            if (recentLogs.size() >= 80) recentLogs.remove(0);
            recentLogs.add(line);
        }
    }

    private void showPathDialog() {
        EditText input = new EditText(this);
        input.setText(baseDir);
        input.setSingleLine(true);
        new AlertDialog.Builder(this)
                .setTitle("External Rootfs Base Directory")
                .setMessage("Decoupled from APK. Must contain ios-full/, ios-cache/, MTLSimDriver.framework/, vmia-libs/.")
                .setView(input)
                .setPositiveButton("Save", (d, w) -> {
                    String val = input.getText().toString().trim();
                    if (!val.isEmpty()) {
                        baseDir = val;
                        getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                                .edit().putString(KEY_BASE_DIR, baseDir).apply();
                        setStatus("Path updated: " + baseDir);
                    }
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void showLogDialog() {
        StringBuilder sb = new StringBuilder();
        synchronized (recentLogs) {
            for (String l : recentLogs) sb.append(l).append('\n');
        }
        TextView tv = new TextView(this);
        tv.setText(sb.length() > 0 ? sb.toString() : "(no logs yet)");
        tv.setTextSize(10f);
        tv.setPadding(24, 16, 24, 16);
        ScrollView sv = new ScrollView(this);
        sv.addView(tv);
        new AlertDialog.Builder(this)
                .setTitle("VMIA Log")
                .setView(sv)
                .setPositiveButton("Close", null)
                .show();
    }

    private synchronized void startVmia() {
        if (running) return;
        File rootfs = new File(baseDir, "ios-full");
        File cacheDir = new File(baseDir, "ios-cache");
        File mtlDir = new File(baseDir, "MTLSimDriver.framework");
        File libsDir = new File(baseDir, "vmia-libs");
        File vmiaHome = new File(baseDir, "vmia-home");
        File runDir = new File(vmiaHome, "run");
        runDir.mkdirs();

        if (!new File(rootfs, "sbin/launchd_sim").exists()) {
            setStatus("Missing " + rootfs.getAbsolutePath() + "/sbin/launchd_sim");
            return;
        }

        String vmiaBin = getApplicationInfo().nativeLibraryDir + "/libvmia.so";
        if (!new File(vmiaBin).exists()) {
            setStatus("Missing " + vmiaBin);
            return;
        }

        // Clean stale framebuffer, shm & tap file
        new File(rootfs, "private/var/mobile/Library/Logs/frame.ppm").delete();
        new File(rootfs, "private/var/mobile/Library/Logs/sfb.log").delete();
        new File(rootfs, "private/var/mobile/tmp/vmia_tap.txt").delete();
        new File(rootfs, "private/var/mobile/tmp/vmia_stop.txt").delete();
        // Seed Offline Dictation Status so SpotlightUIInternal + AFDictationConnection don't spin
        // at 100% CPU when assistantd is absent and real cfprefsd reads preferences from disk.
        File assistantPlist = new File(rootfs, "var/mobile/Library/Preferences/com.apple.assistant.support.plist");
        if (!assistantPlist.exists() || assistantPlist.length() == 0) {
            try {
                File pdir = assistantPlist.getParentFile();
                if (pdir != null) pdir.mkdirs();
                try (java.io.FileOutputStream fos = new java.io.FileOutputStream(assistantPlist)) {
                    fos.write(("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                        + "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                        + "<plist version=\"1.0\"><dict>"
                        + "<key>Offline Dictation Status</key><dict/>"
                        + "<key>Session Language</key><string>en-US</string>"
                        + "</dict></plist>\n").getBytes("UTF-8"));
                }
            } catch (Exception ignored) {}
        }
        // Ensure on-demand medialibraryd is registered in vmia-ui-daemons so Settings -> General -> About
        // can initialize/validate MediaLibrary.sqlitedb via com.apple.medialibraryd.xpc instead of aborting.
        File uiDaemonsDir = new File(rootfs, "vmia-ui-daemons");
        if (uiDaemonsDir.isDirectory()) {
            File mlDst = new File(uiDaemonsDir, "com.apple.medialibraryd.plist");
            File mlSrc = new File(rootfs, "System/Library/LaunchDaemons/com.apple.medialibraryd.plist");
            if (!mlDst.exists() && mlSrc.exists()) {
                copyFileQuiet(mlSrc, mlDst);
            }
        }
        // When BackBoard.axbundle is omitted (--slim rootfs), backboardd never checks in its
        // Accessibility MachServices, leaving launchd_sim holding zombie ports that stall
        // SpringBoard/Preferences for 20 x 1,000ms timeouts. Strip those unserved keys cleanly.
        File bbPlist = new File(rootfs, "vmia-ui-daemons/com.apple.backboardd.plist");
        File bbAxBundle = new File(rootfs, "System/Library/AccessibilityBundles/BackBoard.axbundle/BackBoard");
        if (bbPlist.exists() && !bbAxBundle.exists()) {
            try {
                byte[] raw = java.nio.file.Files.readAllBytes(bbPlist.toPath());
                String xml = new String(raw, java.nio.charset.StandardCharsets.UTF_8);
                if (xml.startsWith("<?xml") && xml.contains("com.apple.accessibility.AXBackBoardServer")) {
                    String cleaned = xml
                        .replaceAll("(?s)\\s*<key>com\\.apple\\.accessibility\\.AXBackBoardServer</key>\\s*<true\\s*/>", "")
                        .replaceAll("(?s)\\s*<key>com\\.apple\\.accessibility\\.gax\\.backboard</key>\\s*<true\\s*/>", "")
                        .replaceAll("(?s)\\s*<key>com\\.apple\\.iphone\\.axserver-systemwide</key>\\s*<true\\s*/>", "");
                    if (!cleaned.equals(xml)) {
                        java.nio.file.Files.write(bbPlist.toPath(), cleaned.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                    }
                }
            } catch (Exception ignored) {}
        }
        File snapFile = new File(baseDir, "ios_home.snap");
        boolean useRestore = snapFile.exists() && snapFile.length() > 0;
        File displayRgba = new File(vmiaHome, "display.rgba");
        File savedRgba = new File(baseDir, "ios_home.rgba");
        if (useRestore && savedRgba.exists() && savedRgba.length() > 0) {
            copyFileQuiet(savedRgba, displayRgba);
        } else {
            displayRgba.delete();
        }
        ahbActive = false;
        ahbLastSlot = -1;
        if (ahbJniLoaded) {
            if (ahbClientFd >= 0) { nativeAhbClose(ahbClientFd); ahbClientFd = -1; }
            if (ahbServerFd >= 0) { nativeAhbClose(ahbServerFd); ahbServerFd = -1; }
        }
        shmMap = null;
        shmPixels = null;
        shmMapW = 0;
        shmMapH = 0;
        lastShmSeq = 0;

        List<String> cmd = new ArrayList<>();
        cmd.add(vmiaBin);
        cmd.add(useRestore ? "restore" : "run");
        cmd.add("--name");
        cmd.add("ios");
        cmd.add("--unsafe");
        cmd.add("--root");
        cmd.add(rootfs.getAbsolutePath() + ":cache=trust");
        if (cacheDir.exists()) {
            cmd.add("-v");
            cmd.add(cacheDir.getAbsolutePath() + ":/ios-cache:immutable");
        }
        if (mtlDir.exists()) {
            cmd.add("-v");
            cmd.add(mtlDir.getAbsolutePath() + ":/System/Library/PrivateFrameworks/MTLSimDriver.framework:immutable");
        }
        if (!useRestore) {
            ensureSimulatorCapabilities(rootfs);
            String[] envs = new String[] {
                "DYLD_ROOT_PATH=/",
                "DYLD_SHARED_CACHE_DIR=/ios-cache/",
                "DYLD_SHARED_REGION=use",
                "SIMULATOR_ROOT=/",
                "IPHONE_SIMULATOR_ROOT=/",
                "SIMULATOR_SHARED_RESOURCES_DIRECTORY=/var/mobile",
                "IPHONE_SHARED_RESOURCES_DIRECTORY=/var/mobile",
                "SIMULATOR_LOG_ROOT=/var/mobile/Library/Logs",
                "SIMULATOR_CAPABILITIES=/VMIA/capabilities.plist",
                "SIMULATOR_MODEL_IDENTIFIER=iPhone17,1",
                "SIMULATOR_UDID=00000000-0000-4000-8000-000000000001",
                "XPC_SIMULATOR_LAUNCHD_NAME=com.apple.CoreSimulator.SimDevice.00000000-0000-4000-8000-000000000001",
                "HOME=/var/mobile",
                "CFFIXED_USER_HOME=/var/mobile",
                "OS_ACTIVITY_MODE=disable",
                "OS_ACTIVITY_DT_MODE=0",
                "GIGACAGE_ENABLED=0",
            };
            for (String e : envs) {
                cmd.add("-e");
                cmd.add(e);
            }
        }
        cmd.add("--gui=headless,screen=1179x2556,wayland=off");
        cmd.add("--debug");
        cmd.add("darwin-gpu=vulkan");
        cmd.add("--debug");
        cmd.add("darwin-air=c");
        cmd.add("--debug");
        cmd.add("darwin-gpu-trace=0");
        cmd.add("--debug");
        cmd.add("darwin-jetsam-budget=" + resolveJetsamBudget());
        File debugArgsFile = new File(baseDir, "debug_args.txt");
        if (debugArgsFile.exists()) {
            try (java.io.BufferedReader br = new java.io.BufferedReader(new java.io.FileReader(debugArgsFile))) {
                String line;
                while ((line = br.readLine()) != null) {
                    line = line.trim();
                    if (!line.isEmpty() && !line.startsWith("#")) {
                        if (line.startsWith("-")) {
                            cmd.add(line);
                        } else {
                            cmd.add("--debug");
                            cmd.add(line);
                        }
                    }
                }
            } catch (Exception ignored) {}
        }
        if (useRestore) {
            cmd.add(snapFile.getAbsolutePath());
        } else {
            cmd.add("/bin/launch_ios_darwin");
            cmd.add("/bootstrap-ui.plist");
        }

        ProcessBuilder pb = new ProcessBuilder(cmd);
        pb.redirectErrorStream(true);
        Map<String, String> env = pb.environment();
        env.put("VMIA_HOME", vmiaHome.getAbsolutePath());
        if (libsDir.exists()) {
            env.put("LD_LIBRARY_PATH", libsDir.getAbsolutePath());
            File llvm = new File(libsDir, "libLLVM.so");
            if (llvm.exists()) env.put("VMIA_LLVM_LIB", llvm.getAbsolutePath());
        }

        try {
            // Bind fresh AHB display socket and remove stale control socket BEFORE spawning libvmia.so
            // so the guest never races into an orphaned ahb.sock from a prior force-stopped run.
            new File(runDir, "ios").delete();
            File ahbSock = new File(runDir, "ahb.sock");
            ahbSock.delete();
            running = true;
            startAhbServer(ahbSock);
            vmiaProcess = pb.start();
            frameCount = 0;
            lastFrameMtime = 0;
            lastFrameSize = 0;
            bootStartMs = System.currentTimeMillis();
            uiHandler.post(() -> toggleBtn.setText("Stop"));
            setStatus(useRestore ? "Restoring iOS 26.1 snapshot..." : "Booting iOS 26.1...");

            File logFile = new File(baseDir, "vmia.log");
            logThread = new Thread(() -> pumpLogs(vmiaProcess, logFile), "vmia-log");
            logThread.start();

            renderThread = new Thread(this::renderLoop, "vmia-render");
            renderThread.start();

            if (useRestore) {
                final Process restoreProc = vmiaProcess;
                final File ctrlSock = new File(runDir, "ios");
                new Thread(() -> {
                    try {
                        // Wait for control socket to appear, then let SpringBoard/backboardd finish
                        // Vulkan resource materialization before nudging the idle Home Screen.
                        long deadline = System.currentTimeMillis() + 10000L;
                        while (running && vmiaProcess == restoreProc && !ctrlSock.exists() &&
                               System.currentTimeMillis() < deadline) {
                            Thread.sleep(100);
                        }
                        Thread.sleep(4500);
                        // Gentle right-peek and snap-back in the lower area above the dock so
                        // SpringBoard + backboardd render the full Home Screen Page 1 automatically.
                        // Retry up to 4 times until at least 4 frames are presented (skipping any
                        // single-frame transitional placeholder).
                        for (int attempt = 0; attempt < 4; attempt++) {
                            if (!running || vmiaProcess != restoreProc || frameCount >= 4) return;
                            int[] xs = new int[] {12000, 15000, 18500, 21000, 17500, 14000, 12000};
                            for (int x : xs) {
                                enqueuePointer(x, 24000, 1);
                                Thread.sleep(30);
                            }
                            enqueuePointer(12000, 24000, 0);
                            Thread.sleep(1500);
                        }
                    } catch (InterruptedException ignored) {
                    }
                }, "vmia-restore-wake").start();
            }
        } catch (Exception ex) {
            appendLog("Start failed: " + ex);
            setStatus("Start failed: " + ex.getMessage());
        }
    }

    private void takeSnapshot() {
        if (!running) {
            setStatus("Start iOS first before taking a snapshot");
            return;
        }
        setStatus("Saving iOS snapshot...");
        new Thread(() -> {
            long t0 = System.currentTimeMillis();
            File vmiaHome = new File(baseDir, "vmia-home");
            File snapFile = new File(baseDir, "ios_home.snap");
            String vmiaBin = getApplicationInfo().nativeLibraryDir + "/libvmia.so";
            try {
                ProcessBuilder pb = new ProcessBuilder(
                        vmiaBin, "snapshot", "--same-cpu", "--exit", "ios", snapFile.getAbsolutePath());
                pb.redirectErrorStream(true);
                pb.environment().put("VMIA_HOME", vmiaHome.getAbsolutePath());
                Process p = pb.start();
                StringBuilder out = new StringBuilder();
                try (BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                    String line;
                    while ((line = br.readLine()) != null) out.append(line).append(' ');
                }
                int rc = p.waitFor();
                long dt = (System.currentTimeMillis() - t0) / 1000L;
                if (rc == 0 && snapFile.exists()) {
                    File displayRgba = new File(vmiaHome, "display.rgba");
                    if (displayRgba.exists() && displayRgba.length() > 0) {
                        copyFileQuiet(displayRgba, new File(baseDir, "ios_home.rgba"));
                    }
                    long mb = snapFile.length() / (1024L * 1024L);
                    setStatus("Snapshot saved: " + mb + " MB in " + dt + "s");
                } else {
                    setStatus("Snapshot failed (" + rc + "): " + out.toString().trim());
                }
            } catch (Exception ex) {
                setStatus("Snapshot error: " + ex.getMessage());
            }
        }, "vmia-snap").start();
    }

    private static void copyFileQuiet(File src, File dst) {
        try (java.io.FileInputStream fis = new java.io.FileInputStream(src);
             FileOutputStream fos = new FileOutputStream(dst)) {
            byte[] buf = new byte[65536];
            int n;
            while ((n = fis.read(buf)) > 0) fos.write(buf, 0, n);
        } catch (Exception ignored) {
        }
    }

    private void pumpLogs(Process proc, File logFile) {
        final long MAX_LOG_BYTES = 4L * 1024L * 1024L;
        long written = 0;
        try (BufferedReader br = new BufferedReader(new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8), 32768);
             java.io.BufferedOutputStream bos = new java.io.BufferedOutputStream(new FileOutputStream(logFile, false), 65536)) {
            String line;
            long lastFlushMs = System.currentTimeMillis();
            while ((line = br.readLine()) != null) {
                if (written < MAX_LOG_BYTES) {
                    byte[] b = (line + "\n").getBytes(StandardCharsets.UTF_8);
                    bos.write(b);
                    written += b.length;
                    long now = System.currentTimeMillis();
                    if (written < 65536L || now - lastFlushMs >= 1000L) {
                        bos.flush();
                        lastFlushMs = now;
                    }
                }
                appendLog(line);
            }
            bos.flush();
        } catch (Exception ignored) {
        }
        int code = -1;
        try { code = proc.waitFor(); } catch (Exception ignored) {}
        final int exitCode = code;
        running = false;
        uiHandler.post(() -> {
            toggleBtn.setText("Start");
            statusText.setText("VMIA exited (code=" + exitCode + ")");
        });
    }

    private synchronized void stopVmia() {
        running = false;
        // Ask vmia to stop gracefully so it persists JIT translations into VMIA_HOME/cache.
        try {
            String vmiaBin = getApplicationInfo().nativeLibraryDir + "/libvmia.so";
            File vmiaHome = new File(baseDir, "vmia-home");
            ProcessBuilder stopPb = new ProcessBuilder(vmiaBin, "stop", "ios");
            stopPb.environment().put("VMIA_HOME", vmiaHome.getAbsolutePath());
            Process sp = stopPb.start();
            sp.waitFor();
        } catch (Exception ignored) {}
        if (vmiaProcess != null) {
            try { vmiaProcess.destroy(); } catch (Exception ignored) {}
            vmiaProcess = null;
        }
        ahbActive = false;
        ahbLastSlot = -1;
        if (ahbJniLoaded) {
            if (ahbClientFd >= 0) { nativeAhbClose(ahbClientFd); ahbClientFd = -1; }
            if (ahbServerFd >= 0) { nativeAhbClose(ahbServerFd); ahbServerFd = -1; }
        }
        shmMap = null;
        shmPixels = null;
        uiHandler.post(() -> {
            toggleBtn.setText("Start");
            statusText.setText("Stopped");
        });
    }

    private void startAhbServer(File sockFile) {
        if (!ahbJniLoaded) return;
        ahbActive = false;
        ahbLastSlot = -1;
        if (ahbClientFd >= 0) { nativeAhbClose(ahbClientFd); ahbClientFd = -1; }
        if (ahbServerFd >= 0) { nativeAhbClose(ahbServerFd); ahbServerFd = -1; }
        final int sfd = nativeAhbOpenServer(sockFile.getAbsolutePath());
        if (sfd < 0) return;
        ahbServerFd = sfd;
        ahbThread = new Thread(() -> {
            while (running && ahbServerFd == sfd) {
                HardwareBuffer[] bufs = new HardwareBuffer[2];
                int cfd = nativeAhbAccept(sfd, bufs);
                if (cfd < 0) break;
                ahbClientFd = cfd;
                for (int i = 0; i < 2; ++i) {
                    if (ahbBitmaps[i] != null) { ahbBitmaps[i].recycle(); ahbBitmaps[i] = null; }
                    if (ahbBuffers[i] != null) { ahbBuffers[i].close(); ahbBuffers[i] = null; }
                    ahbBuffers[i] = bufs[i];
                    if (bufs[i] != null) {
                        ahbBitmaps[i] = Bitmap.wrapHardwareBuffer(bufs[i], null);
                    }
                }
                if (ahbBuffers[0] != null) {
                    int w = ahbBuffers[0].getWidth();
                    int h = ahbBuffers[0].getHeight();
                    if (w > 0 && h > 0) srcCrop.set(0, 0, w, h);
                }
                ahbActive = true;
                long lastHudMs = 0L;
                long fpsWinMs = System.currentTimeMillis();
                long fpsWinFrames = frameCount;
                int curFps = 0;
                while (running && ahbClientFd == cfd) {
                    int slot = nativeAhbWaitSlot(cfd);
                    if (slot < 0) break;
                    ahbLastSlot = slot;
                    frameCount++;
                    drawHardwareFrame(slot);
                    long nowMs = System.currentTimeMillis();
                    if (nowMs - fpsWinMs >= 1000L) {
                        curFps = (int) Math.round((frameCount - fpsWinFrames) * 1000.0 / (nowMs - fpsWinMs));
                        fpsWinMs = nowMs;
                        fpsWinFrames = frameCount;
                    }
                    if (nowMs - lastHudMs >= 500L) {
                        lastHudMs = nowMs;
                        long sec = (nowMs - bootStartMs) / 1000L;
                        setStatus("iOS GPU · " + sec + "s · " + curFps + "fps · " + frameCount + "f");
                    }
                }
                nativeAhbClose(cfd);
                if (ahbClientFd == cfd) ahbClientFd = -1;
                ahbActive = false;
            }
        }, "vmia-ahb");
        ahbThread.setDaemon(true);
        ahbThread.start();
    }

    private void drawHardwareFrame(int slot) {
        if (!surfaceReady || slot < 0 || slot > 1) return;
        Bitmap bmp = ahbBitmaps[slot];
        if (bmp == null) return;
        SurfaceHolder holder = surfaceView.getHolder();
        Canvas canvas = null;
        try {
            canvas = holder.lockHardwareCanvas();
            if (canvas == null) return;
            int cw = canvas.getWidth();
            int ch = canvas.getHeight();
            int sw = bmp.getWidth();
            int sh = bmp.getHeight();
            float scale = Math.min((float) cw / sw, (float) ch / sh);
            int dw = Math.round(sw * scale);
            int dh = Math.round(sh * scale);
            int dx = (cw - dw) / 2;
            int dy = (ch - dh) / 2;
            if (dx > 0 || dy > 0) canvas.drawColor(Color.BLACK);
            dstRect.set(dx, dy, dx + dw, dy + dh);
            canvas.drawBitmap(bmp, null, dstRect, drawPaint);
        } finally {
            if (canvas != null) {
                try { holder.unlockCanvasAndPost(canvas); } catch (Exception ignored) {}
            }
        }
    }

    private void renderLoop() {
        File shmFile = new File(baseDir, "vmia-home/display.rgba");
        File fbFile = new File(baseDir, "ios-full/private/var/mobile/Library/Logs/frame.ppm");
        while (running) {
            try {
                if (ahbActive) {
                    Thread.sleep(100);
                    continue;
                }
                if (surfaceReady) {
                    if (shmFile.exists() && loadShm(shmFile)) {
                        frameCount++;
                        drawCurrentFrame();
                        long sec = (System.currentTimeMillis() - bootStartMs) / 1000L;
                        setStatus("iOS · " + sec + "s · " + frameCount + "f");
                    } else if (shmMap == null && fbFile.exists()) {
                        long mt = fbFile.lastModified();
                        long sz = fbFile.length();
                        if (sz > 64 && (mt != lastFrameMtime || sz != lastFrameSize)) {
                            if (loadPpm(fbFile)) {
                                lastFrameMtime = mt;
                                lastFrameSize = sz;
                                frameCount++;
                                drawCurrentFrame();
                                long sec = (System.currentTimeMillis() - bootStartMs) / 1000L;
                                setStatus("iOS · " + sec + "s · " + frameCount + "f");
                            }
                        }
                    }
                }
                Thread.sleep(16);
            } catch (InterruptedException e) {
                break;
            } catch (Exception ignored) {
            }
        }
    }

    private boolean loadShm(File f) {
        try {
            long len = f.length();
            if (len < 16) return false;
            if (shmMap == null || shmMap.capacity() < len) {
                try (RandomAccessFile raf = new RandomAccessFile(f, "r");
                     FileChannel ch = raf.getChannel()) {
                    MappedByteBuffer m = ch.map(FileChannel.MapMode.READ_ONLY, 0, len);
                    m.order(ByteOrder.LITTLE_ENDIAN);
                    int magic = m.getInt(0);
                    int w = m.getInt(8);
                    int h = m.getInt(12);
                    if (magic != 0x564D4941 || w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
                    if (len < 16L + (long) w * h * 4L) return false;
                    shmMap = m;
                    shmMapW = w;
                    shmMapH = h;
                    ByteBuffer base = (ByteBuffer) m;
                    ByteBuffer dup = base.duplicate();
                    dup.position(16);
                    dup.limit(16 + w * h * 4);
                    shmPixels = dup.slice();
                }
            }
            int seq = shmMap.getInt(4);
            if (seq == 0 || seq == lastShmSeq) return false;
            int w = shmMapW;
            int h = shmMapH;
            if (frameW != w || frameH != h || frameBitmap == null) {
                frameW = w;
                frameH = h;
                frameBitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                srcCrop.set(0, 0, w, h);
            }
            shmPixels.rewind();
            frameBitmap.copyPixelsFromBuffer(shmPixels);
            lastShmSeq = seq;
            return true;
        } catch (Exception e) {
            return false;
        }
    }

    private boolean loadPpm(File f) {
        try (BufferedInputStream in = new BufferedInputStream(new FileInputStream(f), 65536)) {
            String magic = readToken(in);
            if (!"P6".equals(magic)) return false;
            int w = Integer.parseInt(readToken(in));
            int h = Integer.parseInt(readToken(in));
            int maxv = Integer.parseInt(readToken(in));
            if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || maxv != 255) return false;

            int need = w * h * 3;
            if (rgbBuf == null || rgbBuf.length < need) rgbBuf = new byte[need];
            byte[] rgb = rgbBuf;
            int off = 0;
            while (off < need) {
                int r = in.read(rgb, off, need - off);
                if (r <= 0) return false;
                off += r;
            }
            if (frameW != w || frameH != h || frameBitmap == null || pixelBuf == null) {
                frameW = w;
                frameH = h;
                pixelBuf = new int[w * h];
                frameBitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                // Default centered portrait crop for 1179x2556 inside 1280x720
                if (w == 1280 && h == 720) {
                    srcCrop.set(474, 0, 806, 720);
                } else {
                    srcCrop.set(0, 0, w, h);
                }
            }
            int idx = 0;
            for (int i = 0; i < w * h; i++) {
                int r = rgb[idx++] & 0xFF;
                int g = rgb[idx++] & 0xFF;
                int b = rgb[idx++] & 0xFF;
                pixelBuf[i] = 0xFF000000 | (r << 16) | (g << 8) | b;
            }
            frameBitmap.setPixels(pixelBuf, 0, w, 0, 0, w, h);
            return true;
        } catch (Exception e) {
            return false;
        }
    }

    private static String readToken(BufferedInputStream in) throws Exception {
        int c;
        do {
            c = in.read();
            if (c < 0) return "";
            if (c == '#') {
                while (c >= 0 && c != '\n') c = in.read();
            }
        } while (c <= ' ');
        StringBuilder sb = new StringBuilder();
        while (c > ' ') {
            sb.append((char) c);
            c = in.read();
            if (c < 0) break;
        }
        return sb.toString();
    }

    private void drawCurrentFrame() {
        if (ahbActive && ahbLastSlot >= 0) {
            drawHardwareFrame(ahbLastSlot);
            return;
        }
        if (!surfaceReady || frameBitmap == null) return;
        SurfaceHolder holder = surfaceView.getHolder();
        Canvas canvas = null;
        try {
            canvas = holder.lockCanvas();
            if (canvas == null) return;
            canvas.drawColor(Color.BLACK);
            int cw = canvas.getWidth();
            int ch = canvas.getHeight();
            int sw = srcCrop.width();
            int sh = srcCrop.height();
            float scale = Math.min((float) cw / sw, (float) ch / sh);
            int dw = Math.round(sw * scale);
            int dh = Math.round(sh * scale);
            int dx = (cw - dw) / 2;
            int dy = (ch - dh) / 2;
            dstRect.set(dx, dy, dx + dw, dy + dh);
            canvas.drawBitmap(frameBitmap, srcCrop, dstRect, drawPaint);
        } finally {
            if (canvas != null) {
                try { holder.unlockCanvasAndPost(canvas); } catch (Exception ignored) {}
            }
        }
    }

    private void startPointerWorker() {
        pointerThread = new Thread(() -> {
            while (!Thread.currentThread().isInterrupted()) {
                try {
                    String cmd = pointerQueue.take();
                    sendControlCommand(cmd);
                } catch (InterruptedException e) {
                    break;
                }
            }
        }, "vmia-pointer");
        pointerThread.setDaemon(true);
        pointerThread.start();
    }

    private void sendControlCommand(String cmd) {
        File sockFile = new File(baseDir, "vmia-home/run/ios");
        if (!sockFile.exists()) return;
        try (LocalSocket sock = new LocalSocket()) {
            sock.connect(new LocalSocketAddress(sockFile.getAbsolutePath(), LocalSocketAddress.Namespace.FILESYSTEM));
            sock.setSoTimeout(500);
            OutputStream out = sock.getOutputStream();
            out.write((cmd + "\n").getBytes(StandardCharsets.UTF_8));
            out.flush();
            InputStream in = sock.getInputStream();
            byte[] hdr = new byte[5];
            int got = 0;
            while (got < hdr.length) {
                int r = in.read(hdr, got, hdr.length - got);
                if (r <= 0) break;
                got += r;
            }
        } catch (Exception ignored) {
        }
    }

    private void enqueuePointer(int rx, int ry, int buttons) {
        if (rx < 0) rx = 0;
        else if (rx > 32767) rx = 32767;
        if (ry < 0) ry = 0;
        else if (ry > 32767) ry = 32767;
        String cmd = "pointer " + rx + " " + ry + " " + buttons;
        if (!pointerQueue.offer(cmd)) {
            pointerQueue.poll();
            pointerQueue.offer(cmd);
        }
    }

    private void sendHomeGesture() {
        if (!running) return;
        new Thread(() -> {
            try {
                // Hardware iOS Home/Menu button: Consumer page (0x0C in report[1]) + Menu/Home (0x40 in report[2]).
                // Hold 120ms so VMIASimHID's poll timer reliably sees the press before release.
                pointerQueue.offer("keyboard 0000000000400c00");
                Thread.sleep(120);
                pointerQueue.offer("keyboard 0000000000000000");
            } catch (InterruptedException ignored) {
            }
        }, "vmia-home").start();
    }

    private boolean handleTouch(MotionEvent ev) {
        if (!running) return true;
        int left = dstRect.left, top = dstRect.top, width = dstRect.width(), height = dstRect.height();
        if (width <= 1 || height <= 1) {
            int cw = surfaceView.getWidth();
            int ch = surfaceView.getHeight();
            if (cw <= 0 || ch <= 0) return true;
            float scale = Math.min((float) cw / 1179f, (float) ch / 2556f);
            width = Math.round(1179f * scale);
            height = Math.round(2556f * scale);
            left = (cw - width) / 2;
            top = (ch - height) / 2;
        }
        int action = ev.getActionMasked();
        float fx = (ev.getX() - left) / (float) width;
        float fy = (ev.getY() - top) / (float) height;
        if (action == MotionEvent.ACTION_DOWN) {
            if (fx < 0f || fx > 1f || fy < 0f || fy > 1f) {
                touchDown = false;
                return true;
            }
            touchDown = true;
            int rx = Math.round(fx * 32767f);
            int ry = Math.round(fy * 32767f);
            lastTouchRx = rx;
            lastTouchRy = ry;
            lastMoveSendMs = System.currentTimeMillis();
            enqueuePointer(rx, ry, 1);
        } else if (action == MotionEvent.ACTION_MOVE) {
            if (!touchDown) return true;
            long now = System.currentTimeMillis();
            if (now - lastMoveSendMs < 8L) return true;
            fx = Math.max(0f, Math.min(1f, fx));
            fy = Math.max(0f, Math.min(1f, fy));
            int rx = Math.round(fx * 32767f);
            int ry = Math.round(fy * 32767f);
            if (Math.abs(rx - lastTouchRx) < 60 && Math.abs(ry - lastTouchRy) < 60) return true;
            lastTouchRx = rx;
            lastTouchRy = ry;
            lastMoveSendMs = now;
            enqueuePointer(rx, ry, 1);
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            if (!touchDown) return true;
            touchDown = false;
            fx = Math.max(0f, Math.min(1f, fx));
            fy = Math.max(0f, Math.min(1f, fy));
            int rx = Math.round(fx * 32767f);
            int ry = Math.round(fy * 32767f);
            enqueuePointer(rx, ry, 0);
        }
        return true;
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        surfaceReady = true;
        drawCurrentFrame();
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        surfaceReady = true;
        drawCurrentFrame();
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
    }

    private int resolveJetsamBudget() {
        // Android 11 and below do not enforce PhantomProcessKiller.
        if (Build.VERSION.SDK_INT < 31) return 0;
        try {
            // Developer Options -> "Disable child process restrictions"
            String monitor = Settings.Global.getString(
                    getContentResolver(), "settings_enable_monitor_phantom_procs");
            if ("0".equals(monitor) || "false".equalsIgnoreCase(monitor)) return 0;
            String maxStr = Settings.Global.getString(
                    getContentResolver(), "max_phantom_processes");
            int maxPhantom = 32;
            if (maxStr != null && !maxStr.isEmpty()) {
                int parsed = Integer.parseInt(maxStr.trim());
                if (parsed > 0) maxPhantom = parsed;
            }
            // Reserve 4 slots for non-guest host processes (vmia CLI supervisor, Linux broker,
            // transient control helpers, and in-flight fork teardown) so total Android child
            // processes stay strictly below max_phantom_processes.
            return Math.max(12, maxPhantom - 4);
        } catch (Exception ignored) {}
        return 28;
    }

    private static void ensureSimulatorCapabilities(File rootfs) {
        try {
            File vmiaDir = new File(rootfs, "VMIA");
            if (!vmiaDir.exists()) vmiaDir.mkdirs();
            File caps = new File(vmiaDir, "capabilities.plist");
            if (!caps.exists()) {
                String xml =
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n" +
                    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n" +
                    "<plist version=\"1.0\">\n" +
                    "<dict>\n" +
                    "\t<key>capabilities</key>\n" +
                    "\t<dict>\n" +
                    "\t\t<key>ASTC</key><true/>\n" +
                    "\t\t<key>ArtworkTraits</key>\n" +
                    "\t\t<dict>\n" +
                    "\t\t\t<key>ArtworkDeviceIdiom</key><string>phone</string>\n" +
                    "\t\t\t<key>ArtworkDeviceProductDescription</key><string>iPhone 16</string>\n" +
                    "\t\t\t<key>ArtworkDeviceScaleFactor</key><integer>3</integer>\n" +
                    "\t\t\t<key>ArtworkDeviceSubType</key><integer>2556</integer>\n" +
                    "\t\t\t<key>ArtworkDisplayGamut</key><string>P3</string>\n" +
                    "\t\t\t<key>ArtworkDynamicDisplayMode</key><string>0</string>\n" +
                    "\t\t\t<key>CompatibleDeviceFallback</key><string>iPhone16,1</string>\n" +
                    "\t\t\t<key>DevicePerformanceMemoryClass</key><integer>8</integer>\n" +
                    "\t\t\t<key>GraphicsFeatureSetClass</key><string>APPLE9</string>\n" +
                    "\t\t\t<key>GraphicsFeatureSetFallbacks</key><string>APPLE8:APPLE7:APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0</string>\n" +
                    "\t\t</dict>\n" +
                    "\t\t<key>DeviceCornerRadius</key><integer>55</integer>\n" +
                    "\t\t<key>DeviceSupportsDynamicIsland</key><true/>\n" +
                    "\t\t<key>GPSCapability</key><true/>\n" +
                    "\t\t<key>HasThinBezel</key><true/>\n" +
                    "\t\t<key>HomeButtonType</key><integer>2</integer>\n" +
                    "\t\t<key>IsLargeFormatPhone</key><true/>\n" +
                    "\t\t<key>MainScreenClass</key><integer>18</integer>\n" +
                    "\t\t<key>ScreenDimensionsCapability</key>\n" +
                    "\t\t<dict>\n" +
                    "\t\t\t<key>main-screen-class</key><integer>30</integer>\n" +
                    "\t\t\t<key>main-screen-height</key><integer>2556</integer>\n" +
                    "\t\t\t<key>main-screen-orientation</key><integer>0</integer>\n" +
                    "\t\t\t<key>main-screen-pitch</key><integer>460</integer>\n" +
                    "\t\t\t<key>main-screen-scale</key><integer>3</integer>\n" +
                    "\t\t\t<key>main-screen-width</key><integer>1179</integer>\n" +
                    "\t\t</dict>\n" +
                    "\t\t<key>arm64</key><true/>\n" +
                    "\t\t<key>cellular-data</key><true/>\n" +
                    "\t\t<key>contains-cellular-radio</key><true/>\n" +
                    "\t\t<key>device-name</key><string>iPhone Simulator</string>\n" +
                    "\t\t<key>displayGamut</key><string>P3</string>\n" +
                    "\t\t<key>gas-gauge-battery</key><true/>\n" +
                    "\t\t<key>graphicsFeatureSetClass</key><string>APPLE9</string>\n" +
                    "\t\t<key>graphicsFeatureSetFallbacks</key><string>APPLE8:APPLE7:APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0</string>\n" +
                    "\t\t<key>hardware-keyboard</key><true/>\n" +
                    "\t\t<key>hidpi</key><true/>\n" +
                    "\t\t<key>homescreen-wallpaper</key><true/>\n" +
                    "\t\t<key>idiom</key><string>phone</string>\n" +
                    "\t\t<key>ipad</key><false/>\n" +
                    "\t\t<key>location-services</key><true/>\n" +
                    "\t\t<key>marketing-name</key><string>iPhone 16</string>\n" +
                    "\t\t<key>memoryClass</key><integer>8</integer>\n" +
                    "\t\t<key>metal</key><true/>\n" +
                    "\t\t<key>modelIdentifier</key><string>iPhone17,1</string>\n" +
                    "\t\t<key>multitasking</key><true/>\n" +
                    "\t\t<key>opengles-1</key><true/>\n" +
                    "\t\t<key>opengles-2</key><true/>\n" +
                    "\t\t<key>pearl-id</key><true/>\n" +
                    "\t\t<key>subtype</key><integer>2556</integer>\n" +
                    "\t\t<key>touch-id</key><false/>\n" +
                    "\t\t<key>wifi</key><true/>\n" +
                    "\t</dict>\n" +
                    "</dict>\n" +
                    "</plist>\n";
                try (java.io.FileOutputStream fos = new java.io.FileOutputStream(caps)) {
                    fos.write(xml.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                }
            }
            File bootstrap = new File(rootfs, "bootstrap-ui.plist");
            if (bootstrap.exists()) {
                byte[] data = new byte[(int) bootstrap.length()];
                try (java.io.FileInputStream fis = new java.io.FileInputStream(bootstrap)) {
                    int off = 0, r;
                    while (off < data.length && (r = fis.read(data, off, data.length - off)) > 0) off += r;
                }
                String content = new String(data, java.nio.charset.StandardCharsets.UTF_8);
                if (!content.contains("SIMULATOR_CAPABILITIES") && content.contains("<key>SIMULATOR_DEVICE_NAME</key>")) {
                    String updated = content.replace(
                        "<key>SIMULATOR_DEVICE_NAME</key>",
                        "<key>SIMULATOR_CAPABILITIES</key>\n\t\t\t<string>/VMIA/capabilities.plist</string>\n\t\t\t<key>SIMULATOR_DEVICE_NAME</key>");
                    try (java.io.FileOutputStream fos = new java.io.FileOutputStream(bootstrap)) {
                        fos.write(updated.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                    }
                }
            }
        } catch (Exception ignored) {}
    }

    @Override
    protected void onDestroy() {
        stopVmia();
        if (pointerThread != null) pointerThread.interrupt();
        super.onDestroy();
    }
}
