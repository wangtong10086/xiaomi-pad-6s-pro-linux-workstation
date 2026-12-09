package com.xiaomi.sheng.sysctrl;

import android.app.ActivityManager;
import android.app.ActivityTaskManager;
import android.app.ActivityThread;
import android.app.KeyguardManager;
import android.app.WindowConfiguration;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.hardware.display.DisplayManager;
import android.hardware.display.DisplayManagerGlobal;
import android.hardware.display.DisplayTopology;
import android.hardware.display.IDisplayManager;
import android.hardware.display.IDisplayManagerCallback;
import android.media.AudioManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.FileObserver;
import android.os.IBinder;
import android.os.IPowerManager;
import android.os.Looper;
import android.os.Parcel;
import android.os.PowerManager;
import android.os.Process;
import android.os.ServiceManager;
import android.os.SystemClock;
import android.os.SystemProperties;
import android.system.Os;
import android.util.Log;
import android.view.Display;
import android.view.DisplayInfo;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Android-side SysCtrl helper daemon bridging Wi-Fi and Bluetooth Binder/framework APIs
 * over a root-owned AF_UNIX JSON-RPC socket to the Debian system D-Bus bridge,
 * and managing Linux desktop lifecycle + screen-off GUI cgroup freezing.
 */
public final class Main {
    private static final String TAG = "ShengSysCtrl";
    private static final String DEFAULT_SOCKET_PATH = "/mnt/deb_root/run/sheng-hwc/sysctrl.sock";
    private static final String APP_SOCKET_NAME = "sysctrl_app.sock";
    private static final String LINUX_FG_STATE_NAME = "linux_foreground";
    private static final String EXT_CTRL_SOCK_PATH = "/data/adb/sheng-extdisplay/ext_ctrl.sock";
    private static final String EXT_STATE_DIR_PATH = "/data/user/0/com.xiaomi.sheng.extdisplay/files";
    private static final Path EXT_STATE_FILE_PATH = Paths.get(EXT_STATE_DIR_PATH, "state");
    private static final String ACTION_VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION";
    private static final String ACTION_STREAM_MUTE_CHANGED = "android.media.STREAM_MUTE_CHANGED_ACTION";
    private static final String EXTRA_VOLUME_STREAM_TYPE = "android.media.EXTRA_VOLUME_STREAM_TYPE";
    private static final String START_GUI_SCRIPT = "/data/adb/sheng_boot/start-sheng-gui.sh";
    private static final String TERMINAL_PKG = "com.android.virtualization.terminal";
    private static final String DISPLAY_ACTIVITY_CLS = TERMINAL_PKG + ".DisplayActivity";
    private static final String CGROUP_GUI_DIR = "/sys/fs/cgroup/sheng_linux_gui";
    private static final Path CGROUP_GUI_FREEZE_PATH = Paths.get(CGROUP_GUI_DIR, "cgroup.freeze");
    private static final Path CGROUP_GUI_PROCS_PATH = Paths.get(CGROUP_GUI_DIR, "cgroup.procs");
    private static final Path CPUSET_GUI_DIR = Paths.get("/dev/cpuset/sheng_linux_gui");
    private static final Path CPUCTL_GUI_DIR = Paths.get("/dev/cpuctl/sheng_linux_gui");
    private static final Path CPUCTL_RT_DIR = Paths.get("/dev/cpuctl/sheng_linux_rt");
    private static final Path CORE_CTL_CPU3_ENABLE_PATH =
            Paths.get("/sys/devices/system/cpu/cpu3/core_ctl/enable");
    private static final Path CORE_CTL_CPU7_ENABLE_PATH =
            Paths.get("/sys/devices/system/cpu/cpu7/core_ctl/enable");
    private static final Path TTYD_PID_PATH = Paths.get("/mnt/deb_root/tmp/sheng-ttyd.pid");
    private static final long SCREEN_OFF_FREEZE_DELAY_MS = 1500L;
    private static final long ACTIVE_POLL_INTERVAL_MS = 1000L;
    private static final long IDLE_SAFETY_POLL_INTERVAL_MS = 30_000L;
    private static final long DEFAULT_PERF_BURST_MS = 800L;
    private static final long FOREGROUND_ENTRY_BURST_MS = 1200L;
    private static final long BACKGROUND_TRANSITION_DEBOUNCE_MS = 500L;
    private static final long CGROUP_SWEEP_INTERVAL_MS = 4000L;
    // SM8550 little A510 cpu_capacity = 280/1024 (27.3%). Keep foreground uclamp.min > 280 so WALT
    // places RT KWin (rt_task_fits_capacity) and active Chrome threads (util >= sched_min_task_util_for_uclamp=51)
    // on mid A715 cores (cpu3..6, cap=855) while <5% idle daemons stay on A510 / deep sleep.
    private static final String GUI_UCLAMP_FG_IDLE = "28\n";
    private static final String GUI_UCLAMP_FG_BURST = "32\n";
    private static final String RT_UCLAMP_FG_IDLE = "30\n";
    private static final String RT_UCLAMP_FG_BURST = "40\n";
    private static final int SF_TRANSACTION_SET_COLOR_MATRIX = 1015;
    private static final String SF_INTERFACE_TOKEN = "android.ui.ISurfaceComposer";
    private static final int NIGHT_LIGHT_MIN_TEMP = 1000;
    private static final int NIGHT_LIGHT_NEUTRAL_TEMP = 6500;
    // Matches sheng_nightlight/nightlight_tint.cpp 1000K..6500K (100K step) Tanner-Helland LUT
    private static final float[][] NIGHT_LIGHT_RGB_LUT = {
        {1.000000f, 0.181727f, 0.000000f}, // 1000K
        {1.000000f, 0.255037f, 0.000000f}, // 1100K
        {1.000000f, 0.309421f, 0.000000f}, // 1200K
        {1.000000f, 0.353574f, 0.000000f}, // 1300K
        {1.000000f, 0.390915f, 0.000000f}, // 1400K
        {1.000000f, 0.423228f, 0.000000f}, // 1500K
        {1.000000f, 0.451599f, 0.000000f}, // 1600K
        {1.000000f, 0.476759f, 0.000000f}, // 1700K
        {1.000000f, 0.499237f, 0.000000f}, // 1800K
        {1.000000f, 0.519434f, 0.000000f}, // 1900K
        {1.000000f, 0.543601f, 0.086799f}, // 2000K
        {1.000000f, 0.566187f, 0.140655f}, // 2100K
        {1.000000f, 0.587350f, 0.183626f}, // 2200K
        {1.000000f, 0.607245f, 0.221380f}, // 2300K
        {1.000000f, 0.626002f, 0.255919f}, // 2400K
        {1.000000f, 0.643731f, 0.288197f}, // 2500K
        {1.000000f, 0.660523f, 0.318739f}, // 2600K
        {1.000000f, 0.676458f, 0.347868f}, // 2700K
        {1.000000f, 0.691605f, 0.375796f}, // 2800K
        {1.000000f, 0.706024f, 0.402671f}, // 2900K
        {1.000000f, 0.719770f, 0.428602f}, // 3000K
        {1.000000f, 0.732888f, 0.453668f}, // 3100K
        {1.000000f, 0.745421f, 0.477936f}, // 3200K
        {1.000000f, 0.757408f, 0.501457f}, // 3300K
        {1.000000f, 0.768883f, 0.524273f}, // 3400K
        {1.000000f, 0.779877f, 0.546423f}, // 3500K
        {1.000000f, 0.790418f, 0.567937f}, // 3600K
        {1.000000f, 0.800533f, 0.588844f}, // 3700K
        {1.000000f, 0.810246f, 0.609170f}, // 3800K
        {1.000000f, 0.819577f, 0.628937f}, // 3900K
        {1.000000f, 0.828548f, 0.648166f}, // 4000K
        {1.000000f, 0.837177f, 0.666877f}, // 4100K
        {1.000000f, 0.845482f, 0.685088f}, // 4200K
        {1.000000f, 0.853479f, 0.702816f}, // 4300K
        {1.000000f, 0.861182f, 0.720078f}, // 4400K
        {1.000000f, 0.868607f, 0.736888f}, // 4500K
        {1.000000f, 0.875766f, 0.753261f}, // 4600K
        {1.000000f, 0.882672f, 0.769212f}, // 4700K
        {1.000000f, 0.889336f, 0.784752f}, // 4800K
        {1.000000f, 0.895769f, 0.799896f}, // 4900K
        {1.000000f, 0.901982f, 0.814655f}, // 5000K
        {1.000000f, 0.909631f, 0.828382f}, // 5100K
        {1.000000f, 0.917109f, 0.841909f}, // 5200K
        {1.000000f, 0.924418f, 0.855237f}, // 5300K
        {1.000000f, 0.931561f, 0.868369f}, // 5400K
        {1.000000f, 0.938540f, 0.881305f}, // 5500K
        {1.000000f, 0.945357f, 0.894045f}, // 5600K
        {1.000000f, 0.952016f, 0.906590f}, // 5700K
        {1.000000f, 0.958519f, 0.918940f}, // 5800K
        {1.000000f, 0.964871f, 0.931097f}, // 5900K
        {1.000000f, 0.971074f, 0.943060f}, // 6000K
        {1.000000f, 0.977134f, 0.954830f}, // 6100K
        {1.000000f, 0.983052f, 0.966408f}, // 6200K
        {1.000000f, 0.988833f, 0.977795f}, // 6300K
        {1.000000f, 0.994481f, 0.988992f}, // 6400K
        {1.000000f, 1.000000f, 1.000000f}, // 6500K
    };
    private static final int PERF_STATE_UNKNOWN = -1;
    private static final int PERF_STATE_BACKGROUND = 0;
    private static final int PERF_STATE_FG_IDLE = 1;
    private static final int PERF_STATE_FG_BURST = 2;

    private static final Set<ClientSession> sClients = ConcurrentHashMap.newKeySet();
    private static final AtomicBoolean sWifiDirty = new AtomicBoolean(false);
    private static final AtomicBoolean sBtDirty = new AtomicBoolean(false);
    private static final AtomicBoolean sVolumeDirty = new AtomicBoolean(false);
    private static final AtomicBoolean sBrightnessDirty = new AtomicBoolean(false);
    private static final AtomicBoolean sDisplayDirty = new AtomicBoolean(false);
    private static final AtomicBoolean sRunning = new AtomicBoolean(true);
    private static final AtomicBoolean sScreenOn = new AtomicBoolean(true);
    private static final AtomicBoolean sLinuxForeground = new AtomicBoolean(false);
    private static final AtomicBoolean sLinuxForegroundExplicit = new AtomicBoolean(false);
    private static final AtomicBoolean sLinuxVisiblePerfHold = new AtomicBoolean(false);
    private static final AtomicInteger sLinuxDisplayId = new AtomicInteger(-1);
    private static final AtomicLong sBgTransitionSeq = new AtomicLong(0L);
    private static volatile int sLastKnownLinuxDisplayId = Display.DEFAULT_DISPLAY;
    private static final AtomicBoolean sLinuxPerfBoosted = new AtomicBoolean(false);
    private static final AtomicInteger sLinuxPerfState = new AtomicInteger(PERF_STATE_UNKNOWN);
    private static final AtomicBoolean sLinuxCoreCtlDisabled = new AtomicBoolean(false);
    private static final AtomicBoolean sStoppingLinux = new AtomicBoolean(false);
    private static volatile int sBoostedKwinPid = -1;
    private static volatile int sBoostedMuxPid = -1;
    private static volatile int sBoostedXwlPid = -1;
    private static volatile long sLastCgroupSweepMs = 0L;
    private static volatile boolean sNightLightRequestedActive = false;
    private static volatile int sNightLightRequestedTemp = NIGHT_LIGHT_NEUTRAL_TEMP;
    private static volatile float sNightLightRequestedR = 1.0f;
    private static volatile float sNightLightRequestedG = 1.0f;
    private static volatile float sNightLightRequestedB = 1.0f;
    private static volatile boolean sNightLightAppliedActive = false;
    private static volatile float sNightLightAppliedR = 1.0f;
    private static volatile float sNightLightAppliedG = 1.0f;
    private static volatile float sNightLightAppliedB = 1.0f;
    private static volatile Path sLinuxFgStatePath = Paths.get("/mnt/deb_root/run/sheng-hwc", LINUX_FG_STATE_NAME);
    private static volatile int sLastObservedExtBrightness = -1;
    private static volatile boolean sVolumeReceiverRegistered = false;
    private static final Object DESKTOP_OP_LOCK = new Object();
    private static final Object WATCHER_LOCK = new Object();
    private static final Object CGROUP_LOCK = new Object();
    private static final Object PERF_LOCK = new Object();
    private static final Object NIGHT_LIGHT_LOCK = new Object();
    private static final Object CORE_CTL_LOCK = new Object();
    private static final Object BRIGHTNESS_OP_LOCK = new Object();
    private static final Object VOLUME_OP_LOCK = new Object();

    private static WifiController sWifi;
    private static BluetoothController sBt;
    private static volatile AudioManager sAudioManager;
    private static volatile IPowerManager sPower;
    private static volatile IDisplayManager sDisplayManager;
    private static volatile IDisplayManagerCallback sDisplayCallback;
    private static volatile boolean sScreenMonitorRegistered = false;
    private static volatile KeyguardManager sKeyguard;
    private static ScheduledExecutorService sFreezeScheduler;
    private static ExecutorService sExtNotifyExecutor;
    private static FileObserver sExtStateObserver;
    private static ScheduledFuture<?> sPendingFreeze;
    private static ScheduledFuture<?> sPendingPerfDecay;
    private static ScheduledFuture<?> sPendingBackgroundTransition;

    private static final class ClientSession {
        final LocalSocket socket;
        final OutputStream out;
        final boolean appOnly;
        final Object writeLock = new Object();
        volatile boolean closed = false;
        volatile boolean subscribeEvents;

        ClientSession(LocalSocket socket, boolean appOnly) throws IOException {
            this.socket = socket;
            this.appOnly = appOnly;
            this.subscribeEvents = !appOnly;
            this.out = socket.getOutputStream();
        }

        void sendLine(String jsonLine) {
            if (closed) {
                return;
            }
            byte[] bytes = (jsonLine + "\n").getBytes(StandardCharsets.UTF_8);
            synchronized (writeLock) {
                if (closed) {
                    return;
                }
                try {
                    out.write(bytes);
                    out.flush();
                } catch (IOException e) {
                    close();
                }
            }
        }

        void close() {
            if (!closed) {
                closed = true;
                sClients.remove(this);
                try {
                    socket.close();
                } catch (IOException ignored) {
                }
            }
        }
    }

    private Main() {}

    public static void main(String[] args) {
        boolean selfTest = false;
        String socketPath = DEFAULT_SOCKET_PATH;

        for (int i = 0; i < args.length; i++) {
            String arg = args[i];
            if ("--self-test".equals(arg)) {
                selfTest = true;
            } else if ("--socket".equals(arg) && i + 1 < args.length) {
                socketPath = args[++i];
            } else if (arg.startsWith("--socket=")) {
                socketPath = arg.substring("--socket=".length());
            }
        }

        try {
            if (Looper.getMainLooper() == null) {
                Looper.prepareMainLooper();
            }
            ActivityThread.initializeMainlineModules();
            ActivityThread at = ActivityThread.systemMain();
            Context ctx = at != null ? at.getSystemContext() : null;
            if (ctx == null) {
                System.err.println("ERROR: ActivityThread.systemMain().getSystemContext() returned null");
                System.exit(2);
                return;
            }

            ExecutorService cbExecutor = Executors.newSingleThreadExecutor(r -> {
                Thread t = new Thread(r, "sysctrl-cb");
                t.setDaemon(true);
                return t;
            });

            sWifi = new WifiController(ctx, cbExecutor, () -> {
                sWifiDirty.set(true);
                wakeWatcher();
            });
            sBt = new BluetoothController(ctx, cbExecutor, () -> {
                sBtDirty.set(true);
                wakeWatcher();
            });
            sPower = IPowerManager.Stub.asInterface(
                    ServiceManager.getService(Context.POWER_SERVICE));
            sKeyguard = ctx.getSystemService(KeyguardManager.class);
            sAudioManager = ctx.getSystemService(AudioManager.class);
            sFreezeScheduler = Executors.newSingleThreadScheduledExecutor(r -> {
                Thread t = new Thread(r, "sysctrl-cgroup");
                t.setDaemon(true);
                return t;
            });
            sExtNotifyExecutor = Executors.newSingleThreadExecutor(r -> {
                Thread t = new Thread(r, "sysctrl-ext-notify");
                t.setDaemon(true);
                return t;
            });
            final String finalSockPath = socketPath;
            Path sockParent = Paths.get(finalSockPath).getParent();
            sLinuxFgStatePath = sockParent != null
                    ? sockParent.resolve(LINUX_FG_STATE_NAME)
                    : Paths.get("/mnt/deb_root/run/sheng-hwc", LINUX_FG_STATE_NAME);

            registerScreenMonitor();
            registerVolumeMonitor(ctx, cbExecutor);
            startExtStateObserver();
            int initLinuxDisp = sScreenOn.get() ? queryLinuxDisplayId() : -1;
            boolean initFg = initLinuxDisp >= 0;
            sLinuxForeground.set(initFg);
            sLinuxDisplayId.set(initFg ? initLinuxDisp : -1);
            if (initFg) {
                sLastKnownLinuxDisplayId = initLinuxDisp;
            } else {
                sLastKnownLinuxDisplayId = resolveDefaultLinuxDisplayId();
            }
            publishLinuxForegroundState(initFg, initFg ? initLinuxDisp : -1, false);
            syncLinuxPerfProfile(true);

            if (selfTest) {
                runSelfTest();
                System.exit(0);
                return;
            }

            int terminalUid = -1;
            try {
                terminalUid = ctx.getPackageManager().getPackageUid(TERMINAL_PKG, 0);
            } catch (PackageManager.NameNotFoundException e) {
                Log.w(TAG, "Terminal package UID not found for " + TERMINAL_PKG + ", restricting app socket to 0600");
            } catch (Throwable t) {
                Log.w(TAG, "Failed resolving UID for " + TERMINAL_PKG, t);
            }

            final String finalAppSockPath = sockParent != null
                    ? sockParent.resolve(APP_SOCKET_NAME).toString()
                    : "/mnt/deb_root/run/sheng-hwc/" + APP_SOCKET_NAME;
            final int finalTerminalUid = terminalUid;

            Runtime.getRuntime().addShutdownHook(new Thread(() -> {
                sRunning.set(false);
                cancelPendingFreeze();
                synchronized (PERF_LOCK) {
                    cancelPendingBackgroundTransitionLocked();
                }
                sLinuxVisiblePerfHold.set(false);
                publishLinuxForegroundState(false, -1, false);
                stopExtStateObserver();
                clearNightLightAndRestore();
                applyLinuxPerfBoost(false);
                thawLinuxGuiCgroup();
                if (!isLinuxSessionActive()) {
                    setCoreCtlEnabled(true, "shutdown_idle");
                }
                wakeWatcher();
                for (ClientSession c : sClients) {
                    c.close();
                }
                try {
                    Files.deleteIfExists(Paths.get(finalSockPath));
                } catch (IOException ignored) {
                }
                try {
                    Files.deleteIfExists(Paths.get(finalAppSockPath));
                } catch (IOException ignored) {
                }
            }, "sysctrl-shutdown"));

            Thread serverThread = new Thread(
                    () -> runSocketServer(finalSockPath, false, 0), "sysctrl-server");
            serverThread.setDaemon(false);
            serverThread.start();

            Thread appServerThread = new Thread(
                    () -> runSocketServer(finalAppSockPath, true, finalTerminalUid), "sysctrl-app-server");
            appServerThread.setDaemon(false);
            appServerThread.start();

            Thread watcherThread = new Thread(Main::runWatcherLoop, "sysctrl-watcher");
            watcherThread.setDaemon(true);
            watcherThread.start();

            Looper.loop();
        } catch (Throwable t) {
            Log.e(TAG, "Fatal error in Main", t);
            t.printStackTrace(System.err);
            System.exit(1);
        }
    }

    private static void runSelfTest() {
        try {
            JSONObject out = new JSONObject();
            out.put("ok", true);
            out.put("pid", Process.myPid());
            out.put("uid", Process.myUid());
            out.put("btReceiverRegistered", sBt.isReceiverRegistered());
            out.put("volumeReceiverRegistered", sVolumeReceiverRegistered);
            out.put("screenMonitorRegistered", sScreenMonitorRegistered);
            out.put("screenOn", sScreenOn.get());
            out.put("powerAvailable", getPowerManager() != null);
            out.put("wifi", sWifi.getStatusJson());
            out.put("bt", sBt.getStatusJson());
            out.put("volume", getVolumeJson());
            out.put("brightness", getActiveBrightnessJson());
            System.out.println(out.toString(2));
        } catch (Exception e) {
            e.printStackTrace(System.err);
            System.exit(1);
        }
    }

    private static void runSocketServer(String sockPath, boolean appOnly, int appUid) {
        Path path = Paths.get(sockPath);
        try {
            Path parent = path.getParent();
            if (parent != null && !Files.isDirectory(parent)) {
                Files.createDirectories(parent);
            }
            Files.deleteIfExists(path);
        } catch (Exception e) {
            Log.e(TAG, "Failed preparing socket directory/file: " + sockPath, e);
            if (!appOnly) {
                System.exit(3);
            }
            return;
        }

        try (LocalSocket bound = new LocalSocket(LocalSocket.SOCKET_STREAM)) {
            bound.bind(new LocalSocketAddress(sockPath, LocalSocketAddress.Namespace.FILESYSTEM));
            try {
                if (appOnly && appUid > 0) {
                    Os.chown(sockPath, 0, appUid);
                    Os.chmod(sockPath, 0660);
                } else {
                    Os.chown(sockPath, 0, 0);
                    Os.chmod(sockPath, 0600);
                }
                if (appOnly) {
                    ShellHelper.runCmd(3000, "/system/bin/chcon",
                            "u:object_r:privapp_data_file:s0", sockPath);
                }
            } catch (Exception e) {
                Log.w(TAG, "Failed setting permissions/ownership on " + sockPath, e);
            }
            LocalServerSocket server = new LocalServerSocket(bound.getFileDescriptor());
            Log.i(TAG, "Listening on AF_UNIX socket " + sockPath
                    + " (uid=" + Process.myUid() + ", appOnly=" + appOnly + ", appUid=" + appUid + ")");

            ExecutorService rpcPool = Executors.newCachedThreadPool(r -> {
                Thread t = new Thread(r, appOnly ? "sysctrl-app-rpc" : "sysctrl-rpc");
                t.setDaemon(true);
                return t;
            });

            while (sRunning.get()) {
                LocalSocket client = server.accept();
                if (client == null) {
                    continue;
                }
                try {
                    ClientSession session = new ClientSession(client, appOnly);
                    sClients.add(session);
                    if (session.subscribeEvents) {
                        wakeWatcher();
                    }
                    rpcPool.execute(() -> handleClient(session));
                } catch (IOException e) {
                    try {
                        client.close();
                    } catch (IOException ignored) {
                    }
                }
            }
        } catch (Throwable t) {
            Log.e(TAG, "Socket server exited unexpectedly (" + sockPath + ")", t);
            if (!appOnly) {
                System.exit(4);
            }
        }
    }

    private static void handleClient(ClientSession session) {
        try (BufferedReader reader = new BufferedReader(
                new InputStreamReader(session.socket.getInputStream(), StandardCharsets.UTF_8))) {
            String line;
            while (sRunning.get() && !session.closed && (line = reader.readLine()) != null) {
                String trimmed = line.trim();
                if (trimmed.isEmpty()) {
                    continue;
                }
                String response = dispatchRequestLine(session, trimmed);
                if (response != null) {
                    session.sendLine(response);
                }
            }
        } catch (IOException ignored) {
        } catch (Throwable t) {
            Log.w(TAG, "Client handler error", t);
        } finally {
            session.close();
        }
    }

    private static String dispatchRequestLine(ClientSession session, String line) {
        Object id = JSONObject.NULL;
        boolean quiet = false;
        try {
            JSONObject req = new JSONObject(line);
            if (req.has("id")) {
                id = req.get("id");
            }
            String method = req.optString("method", "");
            JSONObject params = req.optJSONObject("params");
            if (params == null) {
                params = new JSONObject();
            }
            quiet = req.optBoolean("quiet", false) || params.optBoolean("quiet", false);
            if (quiet) {
                session.subscribeEvents = false;
            }

            if (session.appOnly
                    && !"ping".equals(method)
                    && !"restart_desktop".equals(method)
                    && !"stop_linux".equals(method)
                    && !"start_linux".equals(method)
                    && !"start_ttyd".equals(method)
                    && !"linux_status".equals(method)
                    && !"desktop_status".equals(method)
                    && !"set_ime_with_hard_keyboard".equals(method)
                    && !"set_linux_foreground".equals(method)
                    && !"perf_burst".equals(method)
                    && !"perf_status".equals(method)
                    && !"set_night_light_cct".equals(method)) {
                if (quiet) {
                    return null;
                }
                JSONObject denied = new JSONObject();
                denied.put("id", id);
                denied.put("ok", false);
                denied.put("error", "method not permitted on app socket: " + method);
                return denied.toString();
            }

            JSONObject result = executeMethod(method, params);
            if (quiet) {
                return null;
            }
            JSONObject resp = new JSONObject();
            resp.put("id", id);
            boolean innerOk = result.optBoolean("ok", true);
            resp.put("ok", innerOk);
            if (!innerOk && result.has("error")) {
                resp.put("error", result.optString("error", "operation failed"));
            }
            resp.put("result", result);
            return resp.toString();
        } catch (Throwable t) {
            Log.w(TAG, "RPC dispatch failed for line: " + line, t);
            if (quiet) {
                return null;
            }
            JSONObject err = new JSONObject();
            try {
                err.put("id", id);
                err.put("ok", false);
                err.put("error", t.getClass().getSimpleName() + ": " + String.valueOf(t.getMessage()));
            } catch (JSONException ignored) {
            }
            return err.toString();
        }
    }

    private static IPowerManager getPowerManager() {
        IPowerManager pm = sPower;
        if (pm == null) {
            pm = IPowerManager.Stub.asInterface(
                    ServiceManager.getService(Context.POWER_SERVICE));
            if (pm != null) {
                sPower = pm;
            }
        }
        return pm;
    }

    private static boolean isDisplayStateOn(int displayId) {
        try {
            IDisplayManager dm = getDisplayManager();
            if (dm == null) {
                return true;
            }
            DisplayInfo info = dm.getDisplayInfo(displayId);
            return info != null && info.state == Display.STATE_ON;
        } catch (Throwable ignored) {
            return true;
        }
    }

    private static boolean isExternalOnlyModeActive() {
        if (isDisplayStateOn(Display.DEFAULT_DISPLAY)) {
            return false;
        }
        Map<String, String> ext = readExtStateMap();
        return "1".equals(ext.get("connected")) && "1".equals(ext.get("internal_off"));
    }

    private static int queryLinuxDisplayId() {
        try {
            KeyguardManager km = sKeyguard;
            if (km != null && km.isKeyguardLocked()) {
                return -1;
            }
            List<ActivityManager.RunningTaskInfo> tasks = ActivityTaskManager.getService()
                    .getTasks(8, false, false, Display.INVALID_DISPLAY);
            if (tasks == null) {
                return -1;
            }
            for (ActivityManager.RunningTaskInfo task : tasks) {
                if (task == null || !task.isVisible()) {
                    continue;
                }
                if (task.getWindowingMode() == WindowConfiguration.WINDOWING_MODE_PINNED) {
                    continue;
                }
                ComponentName top = task.topActivity;
                if (top != null
                        && TERMINAL_PKG.equals(top.getPackageName())
                        && DISPLAY_ACTIVITY_CLS.equals(top.getClassName())) {
                    int dispId = task.displayId >= 0 ? task.displayId : Display.DEFAULT_DISPLAY;
                    if (isDisplayStateOn(dispId)) {
                        return dispId;
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed checking foreground task visibility", t);
        }
        return -1;
    }

    private static boolean isLinuxDisplayVisible() {
        return queryLinuxDisplayId() >= 0;
    }

    private static JSONObject executeMethod(String method, JSONObject params) throws Exception {
        switch (method) {
            case "ping": {
                JSONObject res = new JSONObject();
                res.put("ok", true);
                res.put("pong", true);
                res.put("pid", Process.myPid());
                res.put("uid", Process.myUid());
                res.put("btReceiverRegistered", sBt.isReceiverRegistered());
                res.put("screenMonitorRegistered", sScreenMonitorRegistered);
                res.put("screenOn", sScreenOn.get());
                res.put("powerAvailable", getPowerManager() != null);
                return res;
            }
            case "user_activity": {
                boolean onlyIfLinuxForeground = params.optBoolean("onlyIfLinuxForeground", false);
                int eventType = params.optInt("event", PowerManager.USER_ACTIVITY_EVENT_OTHER);
                if (onlyIfLinuxForeground && !isLinuxDisplayVisible()) {
                    JSONObject res = new JSONObject();
                    res.put("ok", true);
                    res.put("triggered", false);
                    return res;
                }
                IPowerManager pm = getPowerManager();
                if (pm != null) {
                    long now = SystemClock.uptimeMillis();
                    if (!onlyIfLinuxForeground && !pm.isInteractive()) {
                        pm.wakeUp(now, PowerManager.WAKE_REASON_WAKE_KEY, "sheng:hid", "android");
                    }
                    pm.userActivity(Display.DEFAULT_DISPLAY, now, eventType, 0);
                }
                if (sLinuxForeground.get()) {
                    triggerLinuxPerfBurst(DEFAULT_PERF_BURST_MS);
                }
                JSONObject res = new JSONObject();
                res.put("ok", true);
                res.put("triggered", pm != null);
                return res;
            }
            case "wifi_status":
                return sWifi.getStatusJson();
            case "wifi_set_enabled":
                return sWifi.setEnabled(params.optBoolean("enabled", true));
            case "wifi_scan":
                return sWifi.startScan();
            case "wifi_connect":
                return sWifi.connect(params);
            case "wifi_disconnect":
                return sWifi.disconnect();
            case "wifi_forget":
                return sWifi.forget(params);
            case "bt_status":
                return sBt.getStatusJson();
            case "bt_set_powered": {
                boolean powered = params.has("powered")
                        ? params.optBoolean("powered", false)
                        : params.optBoolean("enabled", false);
                return sBt.setPowered(powered);
            }
            case "bt_set_discoverable": {
                boolean disc = params.optBoolean("discoverable", false);
                int timeout = params.has("timeoutSec")
                        ? params.optInt("timeoutSec", 120)
                        : params.optInt("timeout", 120);
                return sBt.setDiscoverable(disc, timeout);
            }
            case "bt_set_name":
                return sBt.setName(params.optString("name", ""));
            case "bt_start_discovery":
                return sBt.startDiscovery();
            case "bt_stop_discovery":
                return sBt.stopDiscovery();
            case "bt_pair":
                return sBt.pair(params.optString("address", ""));
            case "bt_cancel_pair":
                return sBt.cancelPair(params.optString("address", ""));
            case "bt_connect":
                return sBt.connect(params.optString("address", ""));
            case "bt_disconnect":
                return sBt.disconnect(params.optString("address", ""));
            case "bt_remove":
                return sBt.remove(params.optString("address", ""));
            case "bt_set_alias":
                return sBt.setAlias(params.optString("address", ""), params.optString("alias", ""));
            case "bt_set_trusted":
                return sBt.setTrusted(params.optString("address", ""), params.optBoolean("trusted", true));
            case "restart_desktop": {
                cancelPendingFreeze();
                clearNightLightAndRestore();
                setCoreCtlEnabled(false, "restart_desktop");
                thawLinuxGuiCgroup();
                JSONObject res = runDesktopScript("--restart", 45000L, false, true);
                sBoostedKwinPid = -1;
                sBoostedMuxPid = -1;
                sBoostedXwlPid = -1;
                syncLinuxPerfProfile(true);
                return res;
            }
            case "restart_plasma": {
                cancelPendingFreeze();
                setCoreCtlEnabled(false, "restart_plasma");
                thawLinuxGuiCgroup();
                JSONObject res = runDesktopScript("--restart-plasma", 25000L, false, true);
                syncLinuxPerfProfile(true);
                return res;
            }
            case "stop_linux": {
                sStoppingLinux.set(true);
                try {
                    cancelPendingFreeze();
                    synchronized (PERF_LOCK) {
                        cancelPendingBackgroundTransitionLocked();
                    }
                    sLinuxVisiblePerfHold.set(false);
                    sLinuxForeground.set(false);
                    sLinuxDisplayId.set(-1);
                    publishLinuxForegroundState(false, -1, true);
                    clearNightLightAndRestore();
                    applyLinuxPerfBoost(false);
                    thawLinuxGuiCgroup();
                    JSONObject res = runDesktopScript("--stop", 25000L, false, true);
                    sBoostedKwinPid = -1;
                    sBoostedMuxPid = -1;
                    sBoostedXwlPid = -1;
                    setCoreCtlEnabled(true, "stop_linux");
                    broadcastEvent("linux_stopped");
                    return res;
                } finally {
                    sStoppingLinux.set(false);
                    syncCoreCtlPolicy("stop_linux_post");
                }
            }
            case "start_linux": {
                cancelPendingFreeze();
                setCoreCtlEnabled(false, "start_linux");
                thawLinuxGuiCgroup();
                JSONObject res = runDesktopScript("--start", 45000L, false, true);
                syncLinuxPerfProfile(true);
                return res;
            }
            case "start_ttyd": {
                setCoreCtlEnabled(false, "start_ttyd");
                JSONObject res = runDesktopScript("--start-ttyd", 15000L, false, true);
                syncCoreCtlPolicy("start_ttyd_post");
                return res;
            }
            case "linux_status":
            case "desktop_status":
                if (sStoppingLinux.get()) {
                    JSONObject st = new JSONObject();
                    st.put("running", false);
                    st.put("stopped", true);
                    st.put("stopping", true);
                    st.put("ttyd_running", false);
                    st.put("frozen", false);
                    st.put("display_sock", false);
                    JSONObject res = new JSONObject();
                    res.put("ok", true);
                    res.put("exitCode", 0);
                    res.put("status", st);
                    res.put("output", st.toString());
                    return res;
                }
                return runDesktopScript("--status", 10000L, true, false);
            case "set_ime_with_hard_keyboard": {
                boolean enabled = params.optBoolean("enabled", false);
                ShellHelper.CmdResult r = ShellHelper.runCmd(
                        3000L,
                        "/system/bin/settings",
                        "put",
                        "secure",
                        "show_ime_with_hard_keyboard",
                        enabled ? "1" : "0");
                JSONObject res = new JSONObject();
                res.put("ok", r.exitCode == 0);
                if (r.exitCode != 0) {
                    res.put("error", (r.stderr != null && !r.stderr.isEmpty())
                            ? r.stderr.trim()
                            : "settings exit=" + r.exitCode);
                }
                return res;
            }
            case "set_linux_foreground": {
                boolean fg = params.optBoolean("foreground", false);
                boolean explicitLeave = params.optBoolean("explicitLeave", false);
                sLinuxForegroundExplicit.set(true);
                if (fg) {
                    int dispId;
                    if (params.has("displayId") && params.optInt("displayId", -1) >= 0) {
                        dispId = params.optInt("displayId", Display.DEFAULT_DISPLAY);
                    } else {
                        int queried = queryLinuxDisplayId();
                        dispId = queried >= 0 ? queried : resolveDefaultLinuxDisplayId();
                    }
                    synchronized (PERF_LOCK) {
                        cancelPendingBackgroundTransitionLocked();
                    }
                    sLinuxVisiblePerfHold.set(false);
                    boolean prevFg = sLinuxForeground.getAndSet(true);
                    int prevDisp = sLinuxDisplayId.getAndSet(dispId);
                    int prevKnown = sLastKnownLinuxDisplayId;
                    if (dispId >= 0) {
                        sLastKnownLinuxDisplayId = dispId;
                    }
                    publishLinuxForegroundState(true, dispId, true);
                    syncNightLightSurfaceFlinger();
                    syncLinuxPerfProfile(!prevFg);
                    if (!prevFg || prevDisp != dispId || prevKnown != dispId) {
                        sDisplayDirty.set(true);
                        sBrightnessDirty.set(true);
                        sVolumeDirty.set(true);
                        wakeWatcher();
                    }
                } else {
                    if (!sScreenOn.get() || sStoppingLinux.get()) {
                        synchronized (PERF_LOCK) {
                            cancelPendingBackgroundTransitionLocked();
                        }
                        applyConfirmedBackgroundState();
                    } else {
                        schedulePendingBackgroundTransition(explicitLeave);
                    }
                }
                JSONObject res = buildPerfStatusJson();
                res.put("ok", true);
                return res;
            }
            case "set_night_light_cct": {
                return setNightLightCct(params);
            }
            case "perf_burst": {
                long durationMs = params.optLong("durationMs", DEFAULT_PERF_BURST_MS);
                triggerLinuxPerfBurst(durationMs);
                JSONObject res = new JSONObject();
                res.put("ok", true);
                return res;
            }
            case "perf_status": {
                JSONObject res = buildPerfStatusJson();
                res.put("ok", true);
                return res;
            }
            case "get_volume":
                return getVolumeJson();
            case "set_volume": {
                Integer pct = params.has("percent") ? params.optInt("percent", -1) : null;
                Boolean muted = params.has("muted") ? params.optBoolean("muted", false) : null;
                return setVolume(pct, muted);
            }
            case "step_volume": {
                int delta = params.optInt("delta", 0);
                return stepVolume(delta);
            }
            case "toggle_mute":
                return toggleMute();
            case "get_active_brightness":
                return getActiveBrightnessJson();
            case "set_active_brightness": {
                int target = params.has("brightness")
                        ? params.optInt("brightness", 50)
                        : params.optInt("value", 50);
                return setActiveBrightness(target);
            }
            case "step_active_brightness": {
                int delta = params.optInt("delta", 0);
                return stepActiveBrightness(delta);
            }
            default: {
                JSONObject err = new JSONObject();
                err.put("ok", false);
                err.put("error", "unknown method: " + method);
                return err;
            }
        }
    }

    private static JSONObject runDesktopScript(
            String actionArg, long timeoutMs, boolean statusJson, boolean lockOp)
            throws JSONException {
        if (lockOp) {
            synchronized (DESKTOP_OP_LOCK) {
                return runDesktopScriptUnlocked(actionArg, timeoutMs, statusJson);
            }
        }
        return runDesktopScriptUnlocked(actionArg, timeoutMs, statusJson);
    }

    private static JSONObject runDesktopScriptUnlocked(
            String actionArg, long timeoutMs, boolean statusJson) throws JSONException {
        Path script = Paths.get(START_GUI_SCRIPT);
        if (!Files.isRegularFile(script)) {
            JSONObject err = new JSONObject();
            err.put("ok", false);
            err.put("error", "missing script: " + START_GUI_SCRIPT);
            return err;
        }
        ShellHelper.CmdResult r = statusJson
                ? ShellHelper.runCmd(timeoutMs, "/system/bin/sh", START_GUI_SCRIPT, actionArg, "--json")
                : ShellHelper.runCmd(timeoutMs, "/system/bin/sh", START_GUI_SCRIPT, actionArg);

        JSONObject res = new JSONObject();
        boolean ok = r.exitCode == 0;
        res.put("ok", ok);
        res.put("exitCode", r.exitCode);
        String outTrim = r.stdout != null ? r.stdout.trim() : "";
        String errTrim = r.stderr != null ? r.stderr.trim() : "";
        if (statusJson && !outTrim.isEmpty()) {
            try {
                res.put("status", new JSONObject(outTrim));
            } catch (JSONException ignored) {
            }
        }
        res.put("output", outTrim);
        if (!errTrim.isEmpty()) {
            res.put("stderr", errTrim);
        }
        if (!ok) {
            res.put("error", !errTrim.isEmpty() ? errTrim
                    : (!outTrim.isEmpty() ? outTrim : ("exitCode=" + r.exitCode)));
        }
        return res;
    }

    private static void logInfo(String msg) {
        Log.i(TAG, msg);
        System.out.println(TAG + ": " + msg);
        System.out.flush();
    }

    private static void logWarn(String msg, Throwable t) {
        if (t != null) {
            Log.w(TAG, msg, t);
            System.err.println(TAG + ": WARN " + msg + ": " + t);
        } else {
            Log.w(TAG, msg);
            System.err.println(TAG + ": WARN " + msg);
        }
        System.err.flush();
    }

    private static IDisplayManager getDisplayManager() {
        IDisplayManager dm = sDisplayManager;
        if (dm == null) {
            dm = IDisplayManager.Stub.asInterface(
                    ServiceManager.getService(Context.DISPLAY_SERVICE));
            if (dm != null) {
                sDisplayManager = dm;
            }
        }
        return dm;
    }

    private static boolean queryScreenOn() {
        boolean displayOn = true;
        boolean interactive = true;
        try {
            IDisplayManager dm = getDisplayManager();
            if (dm != null) {
                int[] ids = dm.getDisplayIds(false);
                if (ids != null && ids.length > 0) {
                    boolean anyPhysicalOn = false;
                    boolean sawPhysical = false;
                    for (int id : ids) {
                        DisplayInfo info = dm.getDisplayInfo(id);
                        if (info == null || info.type == Display.TYPE_VIRTUAL) {
                            continue;
                        }
                        sawPhysical = true;
                        if (info.state == Display.STATE_ON) {
                            anyPhysicalOn = true;
                            break;
                        }
                    }
                    if (sawPhysical) {
                        displayOn = anyPhysicalOn;
                    }
                } else {
                    DisplayInfo info = dm.getDisplayInfo(Display.DEFAULT_DISPLAY);
                    if (info != null) {
                        displayOn = (info.state == Display.STATE_ON);
                    }
                }
            }
        } catch (Throwable t) {
            logWarn("Failed querying display state", t);
        }
        try {
            IPowerManager pm = getPowerManager();
            if (pm != null) {
                interactive = pm.isInteractive();
            }
        } catch (Throwable t) {
            logWarn("Failed querying power interactive state", t);
        }
        return displayOn && interactive;
    }

    private static void registerScreenMonitor() {
        try {
            IDisplayManager dm = getDisplayManager();
            if (dm == null) {
                logWarn("IDisplayManager service unavailable; screen-off freeze disabled", null);
                return;
            }
            IDisplayManagerCallback cb = new IDisplayManagerCallback.Stub() {
                @Override
                public void onDisplayEvent(int displayId, int event) {
                    if (event == DisplayManagerGlobal.EVENT_DISPLAY_BRIGHTNESS_CHANGED) {
                        if (displayId == Display.DEFAULT_DISPLAY
                                && resolveActiveLinuxDisplayId() == Display.DEFAULT_DISPLAY) {
                            sBrightnessDirty.set(true);
                            wakeWatcher();
                        }
                        return;
                    }
                    if (event == DisplayManagerGlobal.EVENT_DISPLAY_ADDED
                            || event == DisplayManagerGlobal.EVENT_DISPLAY_REMOVED) {
                        sDisplayDirty.set(true);
                        sBrightnessDirty.set(true);
                        wakeWatcher();
                    }
                    ScheduledExecutorService exec = sFreezeScheduler;
                    if (exec != null) {
                        exec.execute(Main::handleScreenStateCheck);
                    } else {
                        handleScreenStateCheck();
                    }
                }

                @Override
                public void onTopologyChanged(DisplayTopology topology) {
                }
            };
            long mask = DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_STATE
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_COMMITTED_STATE_CHANGED
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_ADDED
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_REMOVED
                    | DisplayManagerGlobal.INTERNAL_EVENT_FLAG_DISPLAY_BRIGHTNESS_CHANGED;
            dm.registerCallbackWithEventMask(cb, mask);
            sDisplayCallback = cb;
            sScreenMonitorRegistered = true;
            boolean initialOn = queryScreenOn();
            sScreenOn.set(initialOn);
            logInfo("Registered IDisplayManager screen monitor (initialScreenOn=" + initialOn + ")");
            if (!initialOn) {
                scheduleFreezeLinuxGuiCgroup();
            }
        } catch (Throwable t) {
            sScreenMonitorRegistered = false;
            logWarn("Failed registering IDisplayManager screen monitor", t);
        }
    }

    private static void registerVolumeMonitor(Context ctx, ExecutorService executor) {
        boolean callbackOk = false;
        try {
            AudioManager am = sAudioManager;
            if (am != null) {
                am.registerVolumeGroupCallback(executor, new AudioManager.VolumeGroupCallback() {
                    @Override
                    public void onAudioVolumeGroupChanged(int group, int flags) {
                        sVolumeDirty.set(true);
                        wakeWatcher();
                    }
                });
                callbackOk = true;
                logInfo("Registered AudioManager VolumeGroupCallback binder listener");
            }
        } catch (Throwable t) {
            logWarn("Failed registering AudioManager VolumeGroupCallback", t);
        }
        boolean receiverOk = false;
        try {
            IntentFilter filter = new IntentFilter();
            filter.addAction(ACTION_VOLUME_CHANGED);
            filter.addAction(ACTION_STREAM_MUTE_CHANGED);
            BroadcastReceiver receiver = new BroadcastReceiver() {
                @Override
                public void onReceive(Context context, Intent intent) {
                    if (intent == null) {
                        return;
                    }
                    int stream = intent.getIntExtra(EXTRA_VOLUME_STREAM_TYPE, AudioManager.STREAM_MUSIC);
                    if (stream == AudioManager.STREAM_MUSIC || stream < 0) {
                        sVolumeDirty.set(true);
                        wakeWatcher();
                    }
                }
            };
            ctx.registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED);
            receiverOk = true;
        } catch (Throwable t) {
            logWarn("Failed registering volume BroadcastReceiver", t);
        }
        sVolumeReceiverRegistered = callbackOk || receiverOk;
    }

    private static void startExtStateObserver() {
        try {
            java.io.File dir = new java.io.File(EXT_STATE_DIR_PATH);
            if (!dir.isDirectory()) {
                return;
            }
            FileObserver obs = new FileObserver(dir, FileObserver.CLOSE_WRITE | FileObserver.MOVED_TO) {
                @Override
                public void onEvent(int event, String path) {
                    if (!"state".equals(path)) {
                        return;
                    }
                    Map<String, String> st = readExtStateMap();
                    int extB = parseIntOrDefault(st.get("ext_brightness"), -1);
                    if (extB > 0 && extB != sLastObservedExtBrightness) {
                        sLastObservedExtBrightness = extB;
                        if (resolveActiveLinuxDisplayId() > Display.DEFAULT_DISPLAY) {
                            sBrightnessDirty.set(true);
                            wakeWatcher();
                        }
                    }
                }
            };
            obs.startWatching();
            sExtStateObserver = obs;
        } catch (Throwable t) {
            logWarn("Failed starting extdisplay state FileObserver", t);
        }
    }

    private static void stopExtStateObserver() {
        FileObserver obs = sExtStateObserver;
        sExtStateObserver = null;
        if (obs != null) {
            try {
                obs.stopWatching();
            } catch (Throwable ignored) {
            }
        }
    }

    private static void publishLinuxForegroundState(boolean foreground, int displayId, boolean notifyExt) {
        Path target = sLinuxFgStatePath;
        if (target != null) {
            try {
                Path parent = target.getParent();
                if (parent != null && !Files.isDirectory(parent)) {
                    Files.createDirectories(parent);
                }
                Path tmp = Paths.get(target.toString() + ".tmp");
                long ts = System.currentTimeMillis() / 1000L;
                String body = "foreground=" + (foreground ? "1" : "0") + "\n"
                        + "display_id=" + (foreground ? displayId : -1) + "\n"
                        + "ts=" + ts + "\n";
                Files.writeString(tmp, body, StandardCharsets.UTF_8);
                try {
                    Os.chmod(tmp.toString(), 0644);
                } catch (Throwable ignored) {
                }
                Files.move(tmp, target, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
            } catch (Throwable t) {
                logWarn("Failed writing linux_foreground state file", t);
            }
        }
        if (notifyExt) {
            ExecutorService exec = sExtNotifyExecutor;
            if (exec != null) {
                final boolean fgCopy = foreground;
                final int dispCopy = foreground ? displayId : -1;
                exec.execute(() -> {
                    try {
                        JSONObject p = new JSONObject();
                        p.put("foreground", fgCopy);
                        p.put("displayId", dispCopy);
                        callExtCtrlRpc("notify_linux_foreground", p, 350);
                    } catch (Throwable ignored) {
                    }
                });
            }
        }
    }

    private static Map<String, String> readExtStateMap() {
        Map<String, String> map = new HashMap<>();
        try {
            if (!Files.isReadable(EXT_STATE_FILE_PATH)) {
                return map;
            }
            for (String line : Files.readAllLines(EXT_STATE_FILE_PATH, StandardCharsets.UTF_8)) {
                int eq = line.indexOf('=');
                if (eq > 0) {
                    map.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
                }
            }
        } catch (Throwable ignored) {
        }
        return map;
    }

    private static int parseIntOrDefault(String s, int fallback) {
        if (s == null || s.isEmpty()) {
            return fallback;
        }
        try {
            return Integer.parseInt(s);
        } catch (NumberFormatException ignored) {
            return fallback;
        }
    }

    private static int resolveDefaultLinuxDisplayId() {
        Map<String, String> ext = readExtStateMap();
        if ("1".equals(ext.get("connected")) && "1".equals(ext.get("internal_off"))) {
            int extId = parseIntOrDefault(ext.get("ext_id"), -1);
            if (extId > Display.DEFAULT_DISPLAY) {
                return extId;
            }
        }
        return Display.DEFAULT_DISPLAY;
    }

    private static int resolveActiveLinuxDisplayId() {
        int cur = sLinuxDisplayId.get();
        if (cur >= 0) {
            return cur;
        }
        int queried = queryLinuxDisplayId();
        if (queried >= 0) {
            sLastKnownLinuxDisplayId = queried;
            return queried;
        }
        if (sLastKnownLinuxDisplayId > Display.DEFAULT_DISPLAY) {
            // Confirm external display is still connected; otherwise fall back to Display 0.
            Map<String, String> ext = readExtStateMap();
            if ("1".equals(ext.get("connected"))) {
                int extId = parseIntOrDefault(ext.get("ext_id"), sLastKnownLinuxDisplayId);
                return extId > Display.DEFAULT_DISPLAY ? extId : Display.DEFAULT_DISPLAY;
            }
            sLastKnownLinuxDisplayId = Display.DEFAULT_DISPLAY;
        }
        return resolveDefaultLinuxDisplayId();
    }

    private static JSONObject callExtCtrlRpc(String method, JSONObject params, int timeoutMs) {
        Path sockPath = Paths.get(EXT_CTRL_SOCK_PATH);
        if (!Files.exists(sockPath)) {
            return null;
        }
        try (LocalSocket sock = new LocalSocket(LocalSocket.SOCKET_STREAM)) {
            sock.connect(new LocalSocketAddress(EXT_CTRL_SOCK_PATH, LocalSocketAddress.Namespace.FILESYSTEM));
            sock.setSoTimeout(timeoutMs);
            JSONObject req = new JSONObject();
            req.put("id", 1);
            req.put("method", method);
            req.put("params", params != null ? params : new JSONObject());
            OutputStream out = sock.getOutputStream();
            out.write((req.toString() + "\n").getBytes(StandardCharsets.UTF_8));
            out.flush();
            BufferedReader reader = new BufferedReader(
                    new InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8));
            String line = reader.readLine();
            if (line == null || line.trim().isEmpty()) {
                return null;
            }
            JSONObject resp = new JSONObject(line.trim());
            if (!resp.optBoolean("ok", false)) {
                logWarn("ext_ctrl RPC " + method + " returned error: " + resp.optString("error", ""), null);
                return null;
            }
            JSONObject result = resp.optJSONObject("result");
            return result != null ? result : resp;
        } catch (Throwable t) {
            if (!"notify_linux_foreground".equals(method)) {
                logWarn("ext_ctrl RPC " + method + " failed", t);
            }
            return null;
        }
    }

    private static int getInternalBrightnessPercent() {
        try {
            IDisplayManager dm = getDisplayManager();
            if (dm != null) {
                try {
                    float pct = dm.getBrightnessByUnit(
                            Display.DEFAULT_DISPLAY, DisplayManager.BRIGHTNESS_UNIT_PERCENTAGE);
                    if (!Float.isNaN(pct) && pct >= 0f && pct <= 100f) {
                        return Math.max(1, Math.min(100, Math.round(pct)));
                    }
                } catch (Throwable ignored) {
                }
                float linear = dm.getBrightness(Display.DEFAULT_DISPLAY);
                if (!Float.isNaN(linear) && linear >= 0f && linear <= 1f) {
                    return Math.max(1, Math.min(100, Math.round(linear * 100f)));
                }
            }
        } catch (Throwable t) {
            logWarn("Failed querying internal display brightness", t);
        }
        return 50;
    }

    private static int setInternalBrightnessPercent(int targetPct) {
        int clamped = Math.max(1, Math.min(100, targetPct));
        try {
            IDisplayManager dm = getDisplayManager();
            if (dm != null) {
                try {
                    dm.setBrightnessByUnit(
                            Display.DEFAULT_DISPLAY, (float) clamped, DisplayManager.BRIGHTNESS_UNIT_PERCENTAGE);
                    return clamped;
                } catch (Throwable t) {
                    logWarn("setBrightnessByUnit failed, falling back to linear setBrightness", t);
                    dm.setBrightness(Display.DEFAULT_DISPLAY, clamped / 100.0f);
                    return clamped;
                }
            }
        } catch (Throwable t) {
            logWarn("Failed setting internal display brightness", t);
        }
        return getInternalBrightnessPercent();
    }

    private static JSONObject buildBrightnessResponse(
            int displayId, boolean isInternal, String label, int brightness,
            int minBrightness, String backend) throws JSONException {
        JSONObject out = new JSONObject();
        out.put("ok", true);
        out.put("displayId", displayId);
        out.put("displayKey", "display_" + displayId);
        out.put("isInternal", isInternal);
        out.put("label", (label != null && !label.isEmpty()) ? label : (isInternal ? "内置屏幕" : "外接显示器"));
        out.put("brightness", Math.max(minBrightness, Math.min(100, brightness)));
        out.put("minBrightness", minBrightness);
        out.put("maxBrightness", 100);
        out.put("backend", backend != null ? backend : (isInternal ? "backlight" : "hwc"));
        return out;
    }

    private static JSONObject getExternalBrightnessJson(int activeDisplayId) throws JSONException {
        JSONObject rpc = callExtCtrlRpc("get_ext_brightness", new JSONObject(), 1500);
        if (rpc != null) {
            int extId = rpc.optInt("displayId", activeDisplayId);
            if (extId <= 0) {
                extId = activeDisplayId;
            }
            int b = rpc.optInt("brightness", 100);
            sLastObservedExtBrightness = b;
            String label = rpc.optString("name", "");
            String backend = rpc.optString("backend", "hwc");
            return buildBrightnessResponse(extId, false, label, b, 10, backend);
        }
        Map<String, String> st = readExtStateMap();
        int extId = parseIntOrDefault(st.get("ext_id"), activeDisplayId);
        if (extId <= 0) {
            extId = activeDisplayId;
        }
        int b = parseIntOrDefault(st.get("ext_brightness"), 100);
        sLastObservedExtBrightness = b;
        String label = st.getOrDefault("name", "外接显示器");
        String backend = st.getOrDefault("ext_brightness_backend", "hwc");
        return buildBrightnessResponse(extId, false, label, b, 10, backend);
    }

    private static JSONObject getActiveBrightnessJson() throws JSONException {
        synchronized (BRIGHTNESS_OP_LOCK) {
            int dispId = resolveActiveLinuxDisplayId();
            if (dispId <= Display.DEFAULT_DISPLAY) {
                int b = getInternalBrightnessPercent();
                return buildBrightnessResponse(Display.DEFAULT_DISPLAY, true, "内置屏幕", b, 1, "backlight");
            }
            return getExternalBrightnessJson(dispId);
        }
    }

    private static JSONObject setActiveBrightness(int target) throws JSONException {
        synchronized (BRIGHTNESS_OP_LOCK) {
            int dispId = resolveActiveLinuxDisplayId();
            if (dispId <= Display.DEFAULT_DISPLAY) {
                int actual = setInternalBrightnessPercent(target);
                return buildBrightnessResponse(Display.DEFAULT_DISPLAY, true, "内置屏幕", actual, 1, "backlight");
            }
            int clamped = Math.max(10, Math.min(100, target));
            JSONObject p = new JSONObject();
            p.put("value", clamped);
            p.put("showOsd", false);
            JSONObject rpc = callExtCtrlRpc("set_ext_brightness", p, 1500);
            if (rpc != null) {
                int extId = rpc.optInt("displayId", dispId);
                if (extId <= 0) {
                    extId = dispId;
                }
                int b = rpc.optInt("brightness", clamped);
                sLastObservedExtBrightness = b;
                String label = rpc.optString("name", "");
                String backend = rpc.optString("backend", "hwc");
                return buildBrightnessResponse(extId, false, label, b, 10, backend);
            }
            return getExternalBrightnessJson(dispId);
        }
    }

    private static JSONObject stepActiveBrightness(int delta) throws JSONException {
        synchronized (BRIGHTNESS_OP_LOCK) {
            int dispId = resolveActiveLinuxDisplayId();
            if (dispId <= Display.DEFAULT_DISPLAY) {
                int cur = getInternalBrightnessPercent();
                int actual = setInternalBrightnessPercent(cur + delta);
                return buildBrightnessResponse(Display.DEFAULT_DISPLAY, true, "内置屏幕", actual, 1, "backlight");
            }
            JSONObject p = new JSONObject();
            p.put("delta", delta);
            p.put("showOsd", false);
            JSONObject rpc = callExtCtrlRpc("step_ext_brightness", p, 1500);
            if (rpc != null) {
                int extId = rpc.optInt("displayId", dispId);
                if (extId <= 0) {
                    extId = dispId;
                }
                int b = rpc.optInt("brightness", 100);
                sLastObservedExtBrightness = b;
                String label = rpc.optString("name", "");
                String backend = rpc.optString("backend", "hwc");
                return buildBrightnessResponse(extId, false, label, b, 10, backend);
            }
            JSONObject cur = getExternalBrightnessJson(dispId);
            return setActiveBrightness(cur.optInt("brightness", 100) + delta);
        }
    }

    private static JSONObject getVolumeJson() throws JSONException {
        synchronized (VOLUME_OP_LOCK) {
            JSONObject out = new JSONObject();
            AudioManager am = sAudioManager;
            if (am == null) {
                out.put("ok", false);
                out.put("error", "AudioManager unavailable");
                return out;
            }
            int min = am.getStreamMinVolume(AudioManager.STREAM_MUSIC);
            int max = am.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
            int cur = am.getStreamVolume(AudioManager.STREAM_MUSIC);
            boolean muted = am.isStreamMute(AudioManager.STREAM_MUSIC);
            int effectiveIdx = cur;
            if (muted && cur <= min) {
                try {
                    int lastAudible = am.getLastAudibleStreamVolume(AudioManager.STREAM_MUSIC);
                    if (lastAudible > min && lastAudible <= max) {
                        effectiveIdx = lastAudible;
                    }
                } catch (Throwable ignored) {
                }
            }
            int span = Math.max(1, max - min);
            int pct = Math.max(0, Math.min(100, (int) Math.round(((effectiveIdx - min) * 100.0) / span)));
            out.put("ok", true);
            out.put("percent", pct);
            out.put("index", cur);
            out.put("lastAudibleIndex", effectiveIdx);
            out.put("min", min);
            out.put("max", max);
            out.put("muted", muted);
            return out;
        }
    }

    private static JSONObject setVolume(Integer percent, Boolean muted) throws JSONException {
        synchronized (VOLUME_OP_LOCK) {
            AudioManager am = sAudioManager;
            if (am == null) {
                JSONObject out = new JSONObject();
                out.put("ok", false);
                out.put("error", "AudioManager unavailable");
                return out;
            }
            int min = am.getStreamMinVolume(AudioManager.STREAM_MUSIC);
            int max = am.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
            int span = Math.max(1, max - min);
            boolean curMuted = am.isStreamMute(AudioManager.STREAM_MUSIC);

            if (muted != null && muted) {
                if (percent != null && percent >= 0) {
                    int clamped = Math.max(0, Math.min(100, percent));
                    int idx = min + (int) Math.round((clamped * (double) span) / 100.0);
                    idx = Math.max(min, Math.min(max, idx));
                    if (idx == min) {
                        am.setStreamVolume(AudioManager.STREAM_MUSIC, idx, 0);
                    }
                }
                if (!curMuted) {
                    am.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_MUTE, 0);
                }
            } else {
                if (muted != null && !muted && curMuted) {
                    am.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_UNMUTE, 0);
                }
                if (percent != null && percent >= 0) {
                    int clamped = Math.max(0, Math.min(100, percent));
                    int idx = min + (int) Math.round((clamped * (double) span) / 100.0);
                    idx = Math.max(min, Math.min(max, idx));
                    if (idx > min && am.isStreamMute(AudioManager.STREAM_MUSIC)) {
                        am.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_UNMUTE, 0);
                    }
                    am.setStreamVolume(AudioManager.STREAM_MUSIC, idx, 0);
                }
            }
            return getVolumeJson();
        }
    }

    private static JSONObject stepVolume(int delta) throws JSONException {
        synchronized (VOLUME_OP_LOCK) {
            JSONObject cur = getVolumeJson();
            if (!cur.optBoolean("ok", false)) {
                return cur;
            }
            int pct = cur.optInt("percent", 50);
            boolean muted = cur.optBoolean("muted", false);
            int nextPct = Math.max(0, Math.min(100, pct + delta));
            Boolean targetMute = (delta > 0 && muted) ? Boolean.FALSE : null;
            return setVolume(nextPct, targetMute);
        }
    }

    private static JSONObject toggleMute() throws JSONException {
        synchronized (VOLUME_OP_LOCK) {
            AudioManager am = sAudioManager;
            if (am == null) {
                JSONObject out = new JSONObject();
                out.put("ok", false);
                out.put("error", "AudioManager unavailable");
                return out;
            }
            boolean curMuted = am.isStreamMute(AudioManager.STREAM_MUSIC);
            return setVolume(null, !curMuted);
        }
    }

    private static void handleScreenStateCheck() {
        boolean nowOn = queryScreenOn();
        boolean prevOn = sScreenOn.getAndSet(nowOn);
        if (prevOn == nowOn) {
            return;
        }
        if (!nowOn) {
            logInfo("Screen OFF -> dropping Linux perf boost and scheduling cgroup freeze ("
                    + SCREEN_OFF_FREEZE_DELAY_MS + "ms)");
            synchronized (PERF_LOCK) {
                cancelPendingBackgroundTransitionLocked();
            }
            sLinuxVisiblePerfHold.set(false);
            publishLinuxForegroundState(false, -1, false);
            syncNightLightSurfaceFlinger();
            applyLinuxPerfBoost(false);
            scheduleFreezeLinuxGuiCgroup();
        } else {
            logInfo("Screen ON -> thawing Linux GUI cgroup");
            cancelPendingFreeze();
            if (isLinuxSessionActive() && !sStoppingLinux.get()) {
                setCoreCtlEnabled(false, "screen_on_thaw");
            }
            thawLinuxGuiCgroup();
            int dispId = queryLinuxDisplayId();
            if (!sLinuxForegroundExplicit.get() || (!sLinuxForeground.get() && dispId >= 0)) {
                boolean fg = dispId >= 0;
                sLinuxVisiblePerfHold.set(false);
                sLinuxForeground.set(fg);
                sLinuxDisplayId.set(fg ? dispId : -1);
                if (fg) {
                    sLastKnownLinuxDisplayId = dispId;
                }
            }
            boolean curFg = sLinuxForeground.get();
            publishLinuxForegroundState(curFg, curFg ? resolveActiveLinuxDisplayId() : -1, false);
            syncNightLightSurfaceFlinger();
            syncLinuxPerfProfile(curFg);
            if (hasSubscribedClients()) {
                sWifiDirty.set(true);
                sBtDirty.set(true);
                sBrightnessDirty.set(true);
                sVolumeDirty.set(true);
            }
            wakeWatcher();
        }
    }

    private static void scheduleFreezeLinuxGuiCgroup() {
        synchronized (CGROUP_LOCK) {
            if (sPendingFreeze != null) {
                sPendingFreeze.cancel(false);
                sPendingFreeze = null;
            }
            if (sFreezeScheduler == null) {
                return;
            }
            sPendingFreeze = sFreezeScheduler.schedule(() -> {
                if (!sScreenOn.get()) {
                    freezeLinuxGuiCgroup();
                }
            }, SCREEN_OFF_FREEZE_DELAY_MS, TimeUnit.MILLISECONDS);
        }
    }

    private static void cancelPendingFreeze() {
        synchronized (CGROUP_LOCK) {
            if (sPendingFreeze != null) {
                sPendingFreeze.cancel(false);
                sPendingFreeze = null;
            }
        }
    }

    private static void freezeLinuxGuiCgroup() {
        synchronized (CGROUP_LOCK) {
            try {
                if (!Files.isWritable(CGROUP_GUI_FREEZE_PATH)) {
                    logWarn("cgroup.freeze not writable: " + CGROUP_GUI_FREEZE_PATH, null);
                    return;
                }
                if (Files.isReadable(CGROUP_GUI_PROCS_PATH)) {
                    String procs = Files.readString(CGROUP_GUI_PROCS_PATH, StandardCharsets.UTF_8).trim();
                    if (procs.isEmpty()) {
                        syncCoreCtlPolicy("screen_off_empty");
                        return;
                    }
                }
                Files.writeString(CGROUP_GUI_FREEZE_PATH, "1\n", StandardCharsets.UTF_8);
                logInfo("Froze Linux GUI cgroup on screen off");
                setCoreCtlEnabled(true, "screen_off_freeze");
            } catch (Throwable t) {
                logWarn("Failed freezing Linux GUI cgroup", t);
            }
        }
    }

    private static void thawLinuxGuiCgroup() {
        synchronized (CGROUP_LOCK) {
            try {
                if (!Files.isWritable(CGROUP_GUI_FREEZE_PATH)) {
                    return;
                }
                String cur = Files.readString(CGROUP_GUI_FREEZE_PATH, StandardCharsets.UTF_8).trim();
                if (!"0".equals(cur)) {
                    Files.writeString(CGROUP_GUI_FREEZE_PATH, "0\n", StandardCharsets.UTF_8);
                    logInfo("Thawed Linux GUI cgroup");
                }
            } catch (Throwable t) {
                logWarn("Failed thawing Linux GUI cgroup", t);
            }
        }
    }

    private static void writeFileQuiet(Path path, String value) {
        try {
            if (Files.isWritable(path)) {
                Files.writeString(path, value, StandardCharsets.UTF_8);
            }
        } catch (Throwable ignored) {
        }
    }

    private static String readTrimQuiet(Path path) {
        try {
            if (Files.isReadable(path)) {
                return Files.readString(path, StandardCharsets.UTF_8).trim();
            }
        } catch (Throwable ignored) {
        }
        return "";
    }

    private static void ensureLinuxPerfCgroupsLocked() {
        try {
            if (Files.isDirectory(Paths.get("/dev/cpuset"))) {
                if (!Files.isDirectory(CPUSET_GUI_DIR)) {
                    Files.createDirectories(CPUSET_GUI_DIR);
                }
                String mems = readTrimQuiet(Paths.get("/dev/cpuset/top-app/mems"));
                if (mems.isEmpty()) {
                    mems = "0";
                }
                writeFileQuiet(CPUSET_GUI_DIR.resolve("mems"), mems + "\n");
                writeFileQuiet(CPUSET_GUI_DIR.resolve("cpus"), "0-7\n");
            }
            if (Files.isDirectory(Paths.get("/dev/cpuctl"))) {
                if (!Files.isDirectory(CPUCTL_GUI_DIR)) {
                    Files.createDirectories(CPUCTL_GUI_DIR);
                }
                if (!Files.isDirectory(CPUCTL_RT_DIR)) {
                    Files.createDirectories(CPUCTL_RT_DIR);
                }
            }
        } catch (Throwable t) {
            logWarn("Failed creating Linux perf cgroups", t);
        }
    }

    private static volatile java.lang.reflect.Method sSetThreadSchedulerMethod;
    private static volatile boolean sSetThreadSchedulerChecked;

    private static void setRealtimePolicy(int pid, boolean enable) {
        if (pid <= 1) {
            return;
        }
        try {
            if (!sSetThreadSchedulerChecked) {
                sSetThreadSchedulerChecked = true;
                try {
                    sSetThreadSchedulerMethod = Process.class.getMethod(
                            "setThreadScheduler", int.class, int.class, int.class);
                } catch (Throwable ignored) {
                    sSetThreadSchedulerMethod = null;
                }
            }
            java.lang.reflect.Method m = sSetThreadSchedulerMethod;
            if (m != null) {
                // SCHED_RR = 2, SCHED_RESET_ON_FORK = 0x40000000, SCHED_OTHER = 0
                int policy = enable ? (2 | 0x40000000) : 0;
                int prio = enable ? 1 : 0;
                m.invoke(null, pid, policy, prio);
                return;
            }
        } catch (Throwable ignored) {
        }
        // Fallback to Debian util-linux chrt (Android Toybox chrt has a bug with -R)
        if (enable) {
            ShellHelper.runCmd(1000L, "/system/bin/chroot", "/mnt/deb_root",
                    "/usr/bin/chrt", "-r", "-R", "-p", "1", String.valueOf(pid));
        } else {
            ShellHelper.runCmd(1000L, "/system/bin/chroot", "/mnt/deb_root",
                    "/usr/bin/chrt", "-o", "-p", "0", String.valueOf(pid));
        }
    }

    private static float clamp01(double v) {
        if (Double.isNaN(v) || Double.isInfinite(v)) {
            return 1.0f;
        }
        return (float) Math.max(0.0, Math.min(1.0, v));
    }

    private static float[] temperatureToRgbFactors(int temperature) {
        if (temperature >= NIGHT_LIGHT_NEUTRAL_TEMP) {
            return new float[] {1.0f, 1.0f, 1.0f};
        }
        if (temperature <= NIGHT_LIGHT_MIN_TEMP) {
            float[] lo = NIGHT_LIGHT_RGB_LUT[0];
            return new float[] {lo[0], lo[1], lo[2]};
        }
        int offset = temperature - NIGHT_LIGHT_MIN_TEMP;
        int idx = Math.min(offset / 100, NIGHT_LIGHT_RGB_LUT.length - 2);
        float frac = (offset % 100) / 100.0f;
        float[] lo = NIGHT_LIGHT_RGB_LUT[idx];
        float[] hi = NIGHT_LIGHT_RGB_LUT[idx + 1];
        return new float[] {
            lo[0] + (hi[0] - lo[0]) * frac,
            lo[1] + (hi[1] - lo[1]) * frac,
            lo[2] + (hi[2] - lo[2]) * frac
        };
    }

    private static boolean transactSurfaceFlingerColorMatrix(
            boolean enable, float r, float g, float b) {
        IBinder sf = ServiceManager.getService("SurfaceFlinger");
        if (sf == null) {
            Log.w(TAG, "SurfaceFlinger service unavailable for night light matrix");
            return false;
        }
        Parcel data = Parcel.obtain();
        try {
            data.writeInterfaceToken(SF_INTERFACE_TOKEN);
            if (!enable) {
                data.writeInt(0);
            } else {
                data.writeInt(1);
                // Column-major 4x4 diagonal color transform, last row = (0, 0, 0, 1)
                data.writeFloat(r); data.writeFloat(0.0f); data.writeFloat(0.0f); data.writeFloat(0.0f);
                data.writeFloat(0.0f); data.writeFloat(g); data.writeFloat(0.0f); data.writeFloat(0.0f);
                data.writeFloat(0.0f); data.writeFloat(0.0f); data.writeFloat(b); data.writeFloat(0.0f);
                data.writeFloat(0.0f); data.writeFloat(0.0f); data.writeFloat(0.0f); data.writeFloat(1.0f);
            }
            return sf.transact(SF_TRANSACTION_SET_COLOR_MATRIX, data, null, 0);
        } catch (Throwable t) {
            Log.w(TAG, "SurfaceFlinger 1015 transact failed", t);
            return false;
        } finally {
            data.recycle();
        }
    }

    private static void syncNightLightSurfaceFlingerLocked(boolean forceClear) {
        boolean shouldApply = sRunning.get()
                && sScreenOn.get()
                && sLinuxForeground.get()
                && !sStoppingLinux.get()
                && sNightLightRequestedActive;
        if (shouldApply) {
            float r = sNightLightRequestedR;
            float g = sNightLightRequestedG;
            float b = sNightLightRequestedB;
            if (sNightLightAppliedActive
                    && Math.abs(sNightLightAppliedR - r) < 1e-4f
                    && Math.abs(sNightLightAppliedG - g) < 1e-4f
                    && Math.abs(sNightLightAppliedB - b) < 1e-4f) {
                return;
            }
            if (transactSurfaceFlingerColorMatrix(true, r, g, b)) {
                sNightLightAppliedActive = true;
                sNightLightAppliedR = r;
                sNightLightAppliedG = g;
                sNightLightAppliedB = b;
            }
        } else if (sNightLightAppliedActive || forceClear) {
            if (transactSurfaceFlingerColorMatrix(false, 1.0f, 1.0f, 1.0f)) {
                sNightLightAppliedActive = false;
                sNightLightAppliedR = 1.0f;
                sNightLightAppliedG = 1.0f;
                sNightLightAppliedB = 1.0f;
            }
        }
    }

    private static void syncNightLightSurfaceFlinger() {
        synchronized (NIGHT_LIGHT_LOCK) {
            syncNightLightSurfaceFlingerLocked(false);
        }
    }

    private static void clearNightLightAndRestore() {
        synchronized (NIGHT_LIGHT_LOCK) {
            sNightLightRequestedActive = false;
            sNightLightRequestedTemp = NIGHT_LIGHT_NEUTRAL_TEMP;
            sNightLightRequestedR = 1.0f;
            sNightLightRequestedG = 1.0f;
            sNightLightRequestedB = 1.0f;
            syncNightLightSurfaceFlingerLocked(false);
        }
    }

    private static JSONObject setNightLightCct(JSONObject params) throws JSONException {
        int rawTemp = params.has("temperature")
                ? params.optInt("temperature", NIGHT_LIGHT_NEUTRAL_TEMP)
                : params.optInt("kelvin", NIGHT_LIGHT_NEUTRAL_TEMP);
        int temp = Math.max(NIGHT_LIGHT_MIN_TEMP, Math.min(NIGHT_LIGHT_NEUTRAL_TEMP, rawTemp));
        boolean reqActive = params.has("active")
                ? params.optBoolean("active", false)
                : (temp < NIGHT_LIGHT_NEUTRAL_TEMP);
        float r = 1.0f;
        float g = 1.0f;
        float b = 1.0f;
        if (reqActive && temp < NIGHT_LIGHT_NEUTRAL_TEMP) {
            if (params.has("r") && params.has("g") && params.has("b")) {
                r = clamp01(params.optDouble("r", 1.0));
                g = clamp01(params.optDouble("g", 1.0));
                b = clamp01(params.optDouble("b", 1.0));
            } else {
                float[] rgb = temperatureToRgbFactors(temp);
                r = rgb[0];
                g = rgb[1];
                b = rgb[2];
            }
            if (r >= 0.9995f && g >= 0.9995f && b >= 0.9995f) {
                reqActive = false;
                temp = NIGHT_LIGHT_NEUTRAL_TEMP;
                r = 1.0f;
                g = 1.0f;
                b = 1.0f;
            }
        } else {
            reqActive = false;
            temp = NIGHT_LIGHT_NEUTRAL_TEMP;
        }
        synchronized (NIGHT_LIGHT_LOCK) {
            boolean wasActive = sNightLightRequestedActive;
            sNightLightRequestedActive = reqActive;
            sNightLightRequestedTemp = temp;
            sNightLightRequestedR = r;
            sNightLightRequestedG = g;
            sNightLightRequestedB = b;
            syncNightLightSurfaceFlingerLocked(!reqActive && (wasActive || sNightLightAppliedActive));
        }
        JSONObject res = new JSONObject();
        res.put("ok", true);
        res.put("active", sNightLightRequestedActive);
        res.put("applied", sNightLightAppliedActive);
        res.put("temperature", sNightLightRequestedTemp);
        res.put("r", sNightLightRequestedR);
        res.put("g", sNightLightRequestedG);
        res.put("b", sNightLightRequestedB);
        res.put("displayId", resolveActiveLinuxDisplayId());
        return res;
    }

    private static boolean isChromeGpuProcess(int pid) {
        try {
            byte[] raw = Files.readAllBytes(Paths.get("/proc/" + pid + "/cmdline"));
            if (raw.length == 0) {
                return false;
            }
            String cmd = new String(raw, StandardCharsets.ISO_8859_1);
            return cmd.contains("--type=gpu-process");
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static void migrateLinuxGuiPerfCgroupsLocked() {
        if (!Files.isReadable(CGROUP_GUI_PROCS_PATH)) {
            return;
        }
        Path cpusetProcs = CPUSET_GUI_DIR.resolve("cgroup.procs");
        Path cpuctlGuiProcs = CPUCTL_GUI_DIR.resolve("cgroup.procs");
        Path cpuctlRtProcs = CPUCTL_RT_DIR.resolve("cgroup.procs");
        boolean hasCpuset = Files.isWritable(cpusetProcs);
        boolean hasCpuctlGui = Files.isWritable(cpuctlGuiProcs);
        boolean hasCpuctlRt = Files.isWritable(cpuctlRtProcs);
        if (!hasCpuset && !hasCpuctlGui && !hasCpuctlRt) {
            return;
        }

        String raw = readTrimQuiet(CGROUP_GUI_PROCS_PATH);
        if (raw.isEmpty()) {
            return;
        }
        boolean fgActive = sScreenOn.get()
                && (sLinuxForeground.get() || sLinuxVisiblePerfHold.get())
                && !sStoppingLinux.get();
        for (String line : raw.split("\\s+")) {
            if (line.isEmpty()) {
                continue;
            }
            int pid;
            try {
                pid = Integer.parseInt(line);
            } catch (NumberFormatException ignored) {
                continue;
            }
            if (pid <= 1) {
                continue;
            }
            String comm = readTrimQuiet(Paths.get("/proc/" + pid + "/comm"));
            if (comm.isEmpty()) {
                continue;
            }
            String curCg = readTrimQuiet(Paths.get("/proc/" + pid + "/cgroup"));
            String pidLine = pid + "\n";
            if (hasCpuset && !curCg.contains(":cpuset:/sheng_linux_gui")) {
                writeFileQuiet(cpusetProcs, pidLine);
            }
            boolean isKwin = "kwin_wayland_sh".equals(comm);
            boolean isMux = "sheng-input-mux".equals(comm);
            boolean isPw = "sheng-pw-bridge".equals(comm);
            boolean isXwl = "Xwayland".equals(comm);
            boolean isChromeGpu = "chrome".equals(comm) && isChromeGpuProcess(pid);
            boolean wantRtGroup = isKwin || isMux || isPw || isChromeGpu;
            if (wantRtGroup && hasCpuctlRt) {
                if (!curCg.contains(":cpu:/sheng_linux_rt")) {
                    writeFileQuiet(cpuctlRtProcs, pidLine);
                }
            } else if (hasCpuctlGui) {
                if (!curCg.contains(":cpu:/sheng_linux_gui")) {
                    writeFileQuiet(cpuctlGuiProcs, pidLine);
                }
            }

            if (isKwin && sBoostedKwinPid != pid) {
                try {
                    Process.setThreadPriority(pid, -15);
                } catch (Throwable ignored) {
                }
                if (fgActive) {
                    setRealtimePolicy(pid, true);
                }
                sBoostedKwinPid = pid;
            } else if (isMux && sBoostedMuxPid != pid) {
                try {
                    Process.setThreadPriority(pid, -15);
                } catch (Throwable ignored) {
                }
                if (fgActive) {
                    setRealtimePolicy(pid, true);
                }
                sBoostedMuxPid = pid;
            } else if (isPw) {
                try {
                    Process.setThreadPriority(pid, -15);
                } catch (Throwable ignored) {
                }
            } else if (isXwl && sBoostedXwlPid != pid) {
                try {
                    Process.setThreadPriority(pid, -10);
                } catch (Throwable ignored) {
                }
                sBoostedXwlPid = pid;
            }
        }
        sLastCgroupSweepMs = SystemClock.elapsedRealtime();
    }

    private static void maybeSweepLinuxCgroupsLocked() {
        long nowMs = SystemClock.elapsedRealtime();
        if ((nowMs - sLastCgroupSweepMs) >= CGROUP_SWEEP_INTERVAL_MS) {
            migrateLinuxGuiPerfCgroupsLocked();
        }
    }

    private static String perfStateName(int state) {
        switch (state) {
            case PERF_STATE_FG_BURST:
                return "FOREGROUND_BURST";
            case PERF_STATE_FG_IDLE:
                return "FOREGROUND_IDLE";
            default:
                return "BACKGROUND_IDLE";
        }
    }

    private static void cancelPendingPerfDecayLocked() {
        if (sPendingPerfDecay != null) {
            sPendingPerfDecay.cancel(false);
            sPendingPerfDecay = null;
        }
    }

    private static void cancelPendingBackgroundTransitionLocked() {
        sBgTransitionSeq.incrementAndGet();
        if (sPendingBackgroundTransition != null) {
            sPendingBackgroundTransition.cancel(false);
            sPendingBackgroundTransition = null;
        }
    }

    private static void applyConfirmedBackgroundState() {
        sLinuxVisiblePerfHold.set(false);
        sLinuxForeground.set(false);
        sLinuxDisplayId.set(-1);
        publishLinuxForegroundState(false, -1, true);
        syncNightLightSurfaceFlinger();
        applyLinuxPerfBoost(false);
        syncCoreCtlPolicy("bg_confirmed");
    }

    private static void schedulePendingBackgroundTransition(boolean explicitLeave) {
        synchronized (PERF_LOCK) {
            long seq = sBgTransitionSeq.incrementAndGet();
            if (sPendingBackgroundTransition != null) {
                sPendingBackgroundTransition.cancel(false);
                sPendingBackgroundTransition = null;
            }
            if (sFreezeScheduler == null || sFreezeScheduler.isShutdown()) {
                completeDebouncedBackgroundTransition(seq, explicitLeave);
                return;
            }
            sPendingBackgroundTransition = sFreezeScheduler.schedule(
                    () -> completeDebouncedBackgroundTransition(seq, explicitLeave),
                    BACKGROUND_TRANSITION_DEBOUNCE_MS,
                    TimeUnit.MILLISECONDS);
        }
    }

    private static void completeDebouncedBackgroundTransition(long seq, boolean explicitLeave) {
        if (!sRunning.get() || sBgTransitionSeq.get() != seq) {
            return;
        }
        if (!sScreenOn.get() || sStoppingLinux.get()) {
            synchronized (PERF_LOCK) {
                if (sBgTransitionSeq.get() != seq) {
                    return;
                }
                sPendingBackgroundTransition = null;
            }
            applyConfirmedBackgroundState();
            return;
        }
        // Query ActivityTaskManager outside PERF_LOCK to avoid blocking perf IPCs on Binder.
        int visibleDisp = queryLinuxDisplayId();
        boolean extOnly = (visibleDisp > Display.DEFAULT_DISPLAY) && isExternalOnlyModeActive();
        if (sBgTransitionSeq.get() != seq) {
            return;
        }
        synchronized (PERF_LOCK) {
            if (sBgTransitionSeq.get() != seq) {
                return;
            }
            sPendingBackgroundTransition = null;
        }
        if (visibleDisp >= 0) {
            if (extOnly || explicitLeave) {
                // DisplayActivity is still visibly hosting Linux on an active display (e.g.
                // external_only where Display 0 OFF transiently took WM focus, or a display
                // migration / canceled task switch). Keep full foreground state & uclamp.min.
                sLinuxVisiblePerfHold.set(false);
                sLinuxForeground.set(true);
                sLinuxDisplayId.set(visibleDisp);
                sLastKnownLinuxDisplayId = visibleDisp;
                publishLinuxForegroundState(true, visibleDisp, true);
                syncNightLightSurfaceFlinger();
                synchronized (PERF_LOCK) {
                    ensureLinuxPerfCgroupsLocked();
                    if (sLinuxPerfState.get() <= PERF_STATE_BACKGROUND) {
                        applyLinuxPerfStateLocked(PERF_STATE_FG_IDLE);
                    }
                }
                syncCoreCtlPolicy("bg_suppressed_visible");
                logInfo("Suppressed BACKGROUND_IDLE while DisplayActivity visible on active display "
                        + visibleDisp + " (extOnly=" + extOnly + ", explicitLeave=" + explicitLeave + ")");
                return;
            }
            // Non-explicit focus loss while DisplayActivity remains visible on an active display
            // (e.g. extend mode with Android app focused on Display 0, or translucent overlay):
            // drop foreground focus flag for media/OSD routing, but keep FOREGROUND_IDLE uclamp
            // so visible Linux rendering never collapses onto A510 little cores.
            sLinuxVisiblePerfHold.set(true);
            sLinuxForeground.set(false);
            sLinuxDisplayId.set(-1);
            publishLinuxForegroundState(false, -1, true);
            syncNightLightSurfaceFlinger();
            synchronized (PERF_LOCK) {
                cancelPendingPerfDecayLocked();
                ensureLinuxPerfCgroupsLocked();
                applyLinuxPerfStateLocked(PERF_STATE_FG_IDLE);
            }
            syncCoreCtlPolicy("bg_visible_hold");
            logInfo("Holding FOREGROUND_IDLE uclamp while DisplayActivity remains visible on display "
                    + visibleDisp);
            return;
        }
        applyConfirmedBackgroundState();
    }

    private static void applyLinuxPerfStateLocked(int targetState) {
        int prevState = sLinuxPerfState.get();
        if (prevState == targetState) {
            return;
        }
        ensureLinuxPerfCgroupsLocked();
        if (targetState == PERF_STATE_FG_BURST) {
            writeFileQuiet(CPUSET_GUI_DIR.resolve("cpus"), "0-7\n");
            writeFileQuiet(CPUCTL_GUI_DIR.resolve("cpu.shares"), "2048\n");
            writeFileQuiet(CPUCTL_GUI_DIR.resolve("cpu.uclamp.latency_sensitive"), "1\n");
            writeFileQuiet(CPUCTL_GUI_DIR.resolve("cpu.uclamp.min"), GUI_UCLAMP_FG_BURST);
            writeFileQuiet(CPUCTL_RT_DIR.resolve("cpu.shares"), "4096\n");
            writeFileQuiet(CPUCTL_RT_DIR.resolve("cpu.uclamp.latency_sensitive"), "1\n");
            writeFileQuiet(CPUCTL_RT_DIR.resolve("cpu.uclamp.min"), RT_UCLAMP_FG_BURST);
            if (prevState <= PERF_STATE_BACKGROUND) {
                setRealtimePolicy(sBoostedKwinPid, true);
                setRealtimePolicy(sBoostedMuxPid, true);
            }
        } else if (targetState == PERF_STATE_FG_IDLE) {
            writeFileQuiet(CPUSET_GUI_DIR.resolve("cpus"), "0-7\n");
            writeFileQuiet(CPUCTL_GUI_DIR.resolve("cpu.shares"), "1536\n");
            writeFileQuiet(CPUCTL_GUI_DIR.resolve("cpu.uclamp.latency_sensitive"), "0\n");
            writeFileQuiet(CPUCTL_GUI_DIR.resolve("cpu.uclamp.min"), GUI_UCLAMP_FG_IDLE);
            writeFileQuiet(CPUCTL_RT_DIR.resolve("cpu.shares"), "2048\n");
            writeFileQuiet(CPUCTL_RT_DIR.resolve("cpu.uclamp.latency_sensitive"), "0\n");
            writeFileQuiet(CPUCTL_RT_DIR.resolve("cpu.uclamp.min"), RT_UCLAMP_FG_IDLE);
            if (prevState <= PERF_STATE_BACKGROUND) {
                setRealtimePolicy(sBoostedKwinPid, true);
                setRealtimePolicy(sBoostedMuxPid, true);
            }
        } else {
            writeFileQuiet(CPUCTL_GUI_DIR.resolve("cpu.shares"), "1024\n");
            writeFileQuiet(CPUCTL_GUI_DIR.resolve("cpu.uclamp.latency_sensitive"), "0\n");
            writeFileQuiet(CPUCTL_GUI_DIR.resolve("cpu.uclamp.min"), "0\n");
            writeFileQuiet(CPUCTL_RT_DIR.resolve("cpu.shares"), "1024\n");
            writeFileQuiet(CPUCTL_RT_DIR.resolve("cpu.uclamp.latency_sensitive"), "0\n");
            writeFileQuiet(CPUCTL_RT_DIR.resolve("cpu.uclamp.min"), "0\n");
            setRealtimePolicy(sBoostedKwinPid, false);
            setRealtimePolicy(sBoostedMuxPid, false);
        }
        sLinuxPerfState.set(targetState);
        sLinuxPerfBoosted.set(targetState == PERF_STATE_FG_BURST);
        if ((prevState == PERF_STATE_BACKGROUND) != (targetState == PERF_STATE_BACKGROUND)) {
            logInfo("Linux GUI perf profile -> " + perfStateName(targetState));
        }
    }

    private static void triggerLinuxPerfBurst(long durationMs) {
        if (!sRunning.get() || !sScreenOn.get() || !sLinuxForeground.get() || sStoppingLinux.get()) {
            return;
        }
        long clampedMs = Math.max(200L, Math.min(2500L, durationMs));
        synchronized (PERF_LOCK) {
            if (!sRunning.get() || !sScreenOn.get() || !sLinuxForeground.get() || sStoppingLinux.get()) {
                return;
            }
            maybeSweepLinuxCgroupsLocked();
            applyLinuxPerfStateLocked(PERF_STATE_FG_BURST);
            cancelPendingPerfDecayLocked();
            if (sFreezeScheduler != null && !sFreezeScheduler.isShutdown()) {
                sPendingPerfDecay = sFreezeScheduler.schedule(() -> {
                    synchronized (PERF_LOCK) {
                        sPendingPerfDecay = null;
                        if (sScreenOn.get()
                                && (sLinuxForeground.get() || sLinuxVisiblePerfHold.get())
                                && !sStoppingLinux.get()) {
                            applyLinuxPerfStateLocked(PERF_STATE_FG_IDLE);
                        } else {
                            applyLinuxPerfStateLocked(PERF_STATE_BACKGROUND);
                        }
                    }
                }, clampedMs, TimeUnit.MILLISECONDS);
            }
        }
    }

    private static void applyLinuxPerfBoost(boolean boost) {
        synchronized (PERF_LOCK) {
            if (boost) {
                if (sLinuxPerfState.get() <= PERF_STATE_BACKGROUND) {
                    applyLinuxPerfStateLocked(PERF_STATE_FG_BURST);
                    cancelPendingPerfDecayLocked();
                    if (sFreezeScheduler != null && !sFreezeScheduler.isShutdown()) {
                        sPendingPerfDecay = sFreezeScheduler.schedule(() -> {
                            synchronized (PERF_LOCK) {
                                sPendingPerfDecay = null;
                                if (sScreenOn.get() && sLinuxForeground.get() && !sStoppingLinux.get()) {
                                    applyLinuxPerfStateLocked(PERF_STATE_FG_IDLE);
                                } else {
                                    applyLinuxPerfStateLocked(PERF_STATE_BACKGROUND);
                                }
                            }
                        }, FOREGROUND_ENTRY_BURST_MS, TimeUnit.MILLISECONDS);
                    }
                }
            } else {
                cancelPendingPerfDecayLocked();
                applyLinuxPerfStateLocked(PERF_STATE_BACKGROUND);
            }
        }
    }

    private static boolean hasLinuxGuiCgroupProcs() {
        return !readTrimQuiet(CGROUP_GUI_PROCS_PATH).isEmpty();
    }

    private static boolean isTtydAlive() {
        String rawPid = readTrimQuiet(TTYD_PID_PATH);
        if (rawPid.isEmpty()) {
            return false;
        }
        try {
            int pid = Integer.parseInt(rawPid);
            if (pid <= 1) {
                return false;
            }
            return "ttyd".equals(readTrimQuiet(Paths.get("/proc/" + pid + "/comm")));
        } catch (NumberFormatException ignored) {
            return false;
        }
    }

    private static boolean isLinuxSessionActive() {
        return hasLinuxGuiCgroupProcs() || isTtydAlive();
    }

    private static boolean isLinuxGuiCgroupFrozen() {
        return "1".equals(readTrimQuiet(CGROUP_GUI_FREEZE_PATH));
    }

    private static boolean writeCoreCtlEnableIfChanged(Path path, String targetValue) {
        if (!Files.isWritable(path)) {
            return false;
        }
        String cur = readTrimQuiet(path);
        if (targetValue.equals(cur)) {
            return false;
        }
        writeFileQuiet(path, targetValue + "\n");
        return true;
    }

    private static void setCoreCtlEnabled(boolean enabled, String reason) {
        synchronized (CORE_CTL_LOCK) {
            String target = enabled ? "1" : "0";
            boolean changed3 = writeCoreCtlEnableIfChanged(CORE_CTL_CPU3_ENABLE_PATH, target);
            boolean changed7 = writeCoreCtlEnableIfChanged(CORE_CTL_CPU7_ENABLE_PATH, target);
            boolean prevDisabled = sLinuxCoreCtlDisabled.getAndSet(!enabled);
            if (prevDisabled != !enabled || changed3 || changed7) {
                logInfo("Linux core_ctl -> "
                        + (enabled ? "ENABLED (stock)" : "DISABLED (all 8 CPUs active)")
                        + " [reason=" + reason
                        + ", cpu3=" + readTrimQuiet(CORE_CTL_CPU3_ENABLE_PATH)
                        + ", cpu7=" + readTrimQuiet(CORE_CTL_CPU7_ENABLE_PATH) + "]");
            }
        }
    }

    private static void syncCoreCtlPolicy(String reason) {
        boolean shouldDisable = sRunning.get()
                && sScreenOn.get()
                && !sStoppingLinux.get()
                && !isLinuxGuiCgroupFrozen()
                && isLinuxSessionActive();
        setCoreCtlEnabled(!shouldDisable, reason);
    }

    private static void syncLinuxPerfProfile(boolean migrateProcs) {
        boolean shouldBoost = sScreenOn.get()
                && (sLinuxForeground.get() || sLinuxVisiblePerfHold.get())
                && !sStoppingLinux.get();
        synchronized (PERF_LOCK) {
            ensureLinuxPerfCgroupsLocked();
            boolean kwinStale = sBoostedKwinPid <= 0
                    || !Files.exists(Paths.get("/proc/" + sBoostedKwinPid));
            if (migrateProcs || (shouldBoost && kwinStale)) {
                migrateLinuxGuiPerfCgroupsLocked();
            }
        }
        applyLinuxPerfBoost(shouldBoost);
        syncCoreCtlPolicy("perf_sync");
    }

    private static JSONObject buildPerfStatusJson() throws JSONException {
        JSONObject out = new JSONObject();
        out.put("screenOn", sScreenOn.get());
        out.put("linuxForeground", sLinuxForeground.get());
        out.put("visiblePerfHold", sLinuxVisiblePerfHold.get());
        out.put("pendingBackgroundTransition", sPendingBackgroundTransition != null);
        out.put("linuxDisplayId", sLinuxDisplayId.get());
        out.put("activeLinuxDisplayId", resolveActiveLinuxDisplayId());
        out.put("explicitForeground", sLinuxForegroundExplicit.get());
        out.put("boosted", sLinuxPerfBoosted.get());
        out.put("perfState", perfStateName(sLinuxPerfState.get()));
        out.put("linuxSessionActive", isLinuxSessionActive());
        out.put("linuxFrozen", isLinuxGuiCgroupFrozen());
        out.put("coreCtlDisabled", sLinuxCoreCtlDisabled.get());
        out.put("coreCtlCpu3Enable", readTrimQuiet(CORE_CTL_CPU3_ENABLE_PATH));
        out.put("coreCtlCpu7Enable", readTrimQuiet(CORE_CTL_CPU7_ENABLE_PATH));
        out.put("cpusetCpus", readTrimQuiet(CPUSET_GUI_DIR.resolve("cpus")));
        out.put("guiUclampMin", readTrimQuiet(CPUCTL_GUI_DIR.resolve("cpu.uclamp.min")));
        out.put("guiLatencySensitive", readTrimQuiet(CPUCTL_GUI_DIR.resolve("cpu.uclamp.latency_sensitive")));
        out.put("rtUclampMin", readTrimQuiet(CPUCTL_RT_DIR.resolve("cpu.uclamp.min")));
        out.put("rtLatencySensitive", readTrimQuiet(CPUCTL_RT_DIR.resolve("cpu.uclamp.latency_sensitive")));
        out.put("boostedKwinPid", sBoostedKwinPid);
        out.put("boostedMuxPid", sBoostedMuxPid);
        out.put("boostedXwlPid", sBoostedXwlPid);
        out.put("nightLightActive", sNightLightRequestedActive);
        out.put("nightLightApplied", sNightLightAppliedActive);
        out.put("nightLightTemperature", sNightLightRequestedTemp);
        return out;
    }

    private static boolean hasSubscribedClients() {
        for (ClientSession c : sClients) {
            if (!c.closed && c.subscribeEvents) {
                return true;
            }
        }
        return false;
    }

    private static void wakeWatcher() {
        synchronized (WATCHER_LOCK) {
            WATCHER_LOCK.notifyAll();
        }
    }

    private static void runWatcherLoop() {
        long lastSafetyPollMs = SystemClock.elapsedRealtime();
        while (sRunning.get()) {
            try {
                if (!hasSubscribedClients() || !sScreenOn.get()) {
                    synchronized (WATCHER_LOCK) {
                        if (sRunning.get() && (!hasSubscribedClients() || !sScreenOn.get())) {
                            WATCHER_LOCK.wait();
                        }
                    }
                    continue;
                }

                boolean wifiNotify = sWifiDirty.getAndSet(false);
                boolean btNotify = sBtDirty.getAndSet(false);
                boolean volumeNotify = sVolumeDirty.getAndSet(false);
                boolean brightnessNotify = sBrightnessDirty.getAndSet(false);
                boolean displayNotify = sDisplayDirty.getAndSet(false);

                long nowMs = SystemClock.elapsedRealtime();
                long pollIntervalMs = sBt.isActiveWork()
                        ? ACTIVE_POLL_INTERVAL_MS
                        : IDLE_SAFETY_POLL_INTERVAL_MS;

                if (!wifiNotify && !btNotify && !volumeNotify && !brightnessNotify && !displayNotify
                        && (nowMs - lastSafetyPollMs) >= pollIntervalMs) {
                    lastSafetyPollMs = nowMs;
                    if (sWifi.pollCheckChanged()) {
                        wifiNotify = true;
                    }
                    if (sBt.pollCheckChanged()) {
                        btNotify = true;
                    }
                    syncCoreCtlPolicy("watcher_poll");
                    if (sScreenOn.get()
                            && (sLinuxForeground.get() || sLinuxVisiblePerfHold.get())
                            && !sStoppingLinux.get()) {
                        synchronized (PERF_LOCK) {
                            maybeSweepLinuxCgroupsLocked();
                        }
                    }
                    if (sLinuxVisiblePerfHold.get() && !sLinuxForeground.get() && !sStoppingLinux.get()) {
                        int heldDisp = queryLinuxDisplayId();
                        if (heldDisp < 0) {
                            sLinuxVisiblePerfHold.set(false);
                            applyLinuxPerfBoost(false);
                            syncCoreCtlPolicy("watcher_hold_clear");
                        }
                    }
                    if (!sLinuxForegroundExplicit.get()) {
                        int dispId = queryLinuxDisplayId();
                        boolean vis = dispId >= 0;
                        boolean prevVis = sLinuxForeground.getAndSet(vis);
                        int prevDisp = sLinuxDisplayId.getAndSet(vis ? dispId : -1);
                        if (vis != prevVis || prevDisp != (vis ? dispId : -1)) {
                            if (vis) {
                                sLastKnownLinuxDisplayId = dispId;
                            }
                            publishLinuxForegroundState(vis, vis ? dispId : -1, true);
                            syncNightLightSurfaceFlinger();
                            syncLinuxPerfProfile(vis);
                            if (vis) {
                                displayNotify = true;
                                brightnessNotify = true;
                                volumeNotify = true;
                            }
                        }
                    }
                }

                if (wifiNotify) {
                    broadcastEvent("wifi_changed");
                }
                if (btNotify) {
                    broadcastEvent("bt_changed");
                }
                if (displayNotify) {
                    broadcastEvent("display_changed");
                }
                if (brightnessNotify) {
                    broadcastEvent("brightness_changed");
                }
                if (volumeNotify) {
                    broadcastEvent("volume_changed");
                }

                if (sWifiDirty.get() || sBtDirty.get() || sVolumeDirty.get()
                        || sBrightnessDirty.get() || sDisplayDirty.get()) {
                    continue;
                }

                long waitMs = Math.max(250L, pollIntervalMs - (SystemClock.elapsedRealtime() - lastSafetyPollMs));
                synchronized (WATCHER_LOCK) {
                    if (sRunning.get()
                            && !sWifiDirty.get()
                            && !sBtDirty.get()
                            && !sVolumeDirty.get()
                            && !sBrightnessDirty.get()
                            && !sDisplayDirty.get()
                            && hasSubscribedClients()
                            && sScreenOn.get()) {
                        WATCHER_LOCK.wait(waitMs);
                    }
                }
            } catch (InterruptedException ignored) {
                if (!sRunning.get()) {
                    break;
                }
            } catch (Throwable t) {
                Log.w(TAG, "Watcher loop error", t);
            }
        }
    }

    private static void broadcastEvent(String eventName) {
        if (sClients.isEmpty()) {
            return;
        }
        String payload = "{\"event\":\"" + eventName + "\"}";
        Iterator<ClientSession> it = sClients.iterator();
        while (it.hasNext()) {
            ClientSession session = it.next();
            if (!session.subscribeEvents) {
                continue;
            }
            session.sendLine(payload);
        }
    }
}
