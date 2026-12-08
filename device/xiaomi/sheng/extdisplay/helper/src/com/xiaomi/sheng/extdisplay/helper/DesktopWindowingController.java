package com.xiaomi.sheng.extdisplay.helper;

import android.app.ActivityManager;
import android.app.ActivityOptions;
import android.app.ActivityTaskManager;
import android.app.IActivityTaskManager;
import android.app.WindowConfiguration;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.graphics.Rect;
import android.hardware.input.IInputDevicesChangedListener;
import android.hardware.input.IInputManager;
import android.hardware.input.InputManager;
import android.os.Handler;
import android.os.Looper;
import android.os.SELinux;
import android.os.ServiceManager;
import android.os.SystemClock;
import android.system.Os;
import android.util.Log;
import android.view.Display;
import android.view.IDisplayWindowListener;
import android.view.IWindowManager;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;

/**
 * Controls Android 16 Desktop Windowing (WINDOWING_MODE_FREEFORM vs WINDOWING_MODE_FULLSCREEN)
 * on Xiaomi Pad 6S Pro (sheng) internal Display 0 without reboot or frameworks/base changes.
 *
 * Lifecycle & State Machine:
 *  - Cold boot without external display: starts in WINDOWING_MODE_FULLSCREEN (desktopWindowingActive=false).
 *  - External display connects (extend / external_only): automatically latches desktopWindowingActive=true
 *    and switches Display 0 to WINDOWING_MODE_FREEFORM (full Extended Desktop).
 *  - External display disconnects: keeps desktopWindowingActive=true (preserves open floating windows).
 *  - Manual toggle OFF (QS tile or ShengExtDisplay UI): switches Display 0 to WINDOWING_MODE_FULLSCREEN
 *    AND cleanly maximizes/exits open freeform windows on Display 0 back to fullscreen.
 *  - Manual toggle ON: switches Display 0 to WINDOWING_MODE_FREEFORM immediately.
 *  - Race guard: listens to InputManager device changes (0% idle CPU) and re-enforces FULLSCREEN
 *    whenever desktopWindowingActive=false so Nanosic's static virtual keyboard+touchpad never
 *    causes WMShell's DesktopDisplayModeController to silently flip Display 0 back to FREEFORM.
 */
final class DesktopWindowingController {
    private static final String TAG = "ShengDesktopCtrl";

    static final String SOURCE_BOOT_DEFAULT = "boot_default";
    static final String SOURCE_EXT_CONNECTED = "ext_connected";
    static final String SOURCE_EXT_UNPLUGGED_KEPT = "ext_unplugged_kept";
    static final String SOURCE_MANUAL_ON = "manual_on";
    static final String SOURCE_MANUAL_OFF = "manual_off";

    private static final String CFG_DIR = "/data/adb/sheng-extdisplay";
    private static final String RUNTIME_FILE = CFG_DIR + "/desktop_runtime";
    private static final String TILE_SEEDED_FILE = CFG_DIR + "/.desktop_tile_seeded";
    private static final String BOOT_ID_PATH = "/proc/sys/kernel/random/boot_id";

    private static final String APP_PKG = "com.xiaomi.sheng.extdisplay";
    private static final String APP_FILES_DIR = "/data/user/0/" + APP_PKG + "/files";
    private static final String APP_DESKTOP_STATE_FILE = APP_FILES_DIR + "/desktop_state";
    private static final String DESKTOP_TILE_CLS = APP_PKG + ".DesktopModeTileService";

    private static final String DESKTOP_WALLPAPER_PKG = "com.android.systemui";
    private static final String DESKTOP_WALLPAPER_CLS =
            "com.android.wm.shell.desktopmode.DesktopWallpaperActivity";
    private static final String LINUX_VM_PKG = "com.android.virtualization.terminal";

    interface StateListener {
        void onDesktopWindowingStateChanged(boolean active, String source, boolean broadcast);
    }

    private final ScheduledExecutorService mScheduler;
    private final ExecutorService mWorkPool;
    private final StateListener mListener;
    private final Object mLock = new Object();
    private final Object mIoLock = new Object();

    private Context mContext;
    private IWindowManager mWindowManager;
    private String mBootId = "";
    private boolean mActive = false;
    private String mSource = SOURCE_BOOT_DEFAULT;
    private boolean mExtDesktopConnected = false;
    private boolean mInputListenerRegistered = false;
    private boolean mDisplayWindowListenerRegistered = false;
    private InputManager.InputDeviceListener mInputDeviceListener;
    private IInputDevicesChangedListener mRawInputListener;
    private IDisplayWindowListener mDisplayWindowListener;
    private long mLastEnforceMs = 0L;

    private ScheduledFuture<?> mGuardFast;
    private ScheduledFuture<?> mGuardMid;
    private ScheduledFuture<?> mGuardSlow;

    DesktopWindowingController(
            ScheduledExecutorService scheduler,
            ExecutorService workPool,
            StateListener listener) {
        mScheduler = scheduler;
        mWorkPool = workPool;
        mListener = listener;
    }

    void init(Context context, boolean connected, String mode) {
        mContext = context;
        mWindowManager = IWindowManager.Stub.asInterface(
                ServiceManager.getService(Context.WINDOW_SERVICE));
        mBootId = readBootId();

        boolean extEligible = isExternalDesktopEligible(connected, mode);
        boolean active;
        String source;

        synchronized (mLock) {
            mExtDesktopConnected = extEligible;
            if (extEligible) {
                active = true;
                source = SOURCE_EXT_CONNECTED;
            } else {
                RuntimeState restored = loadSameBootRuntimeState();
                if (restored != null) {
                    active = restored.active;
                    source = restored.source;
                } else {
                    // Cold boot with no external display: always start clean in Fullscreen mode.
                    active = false;
                    source = SOURCE_BOOT_DEFAULT;
                }
            }
            mActive = active;
            mSource = source;
        }

        registerInputDeviceGuard();
        registerDisplayWindowGuard();
        applyDefaultDisplayWindowingMode(
                active ? WindowConfiguration.WINDOWING_MODE_FREEFORM
                        : WindowConfiguration.WINDOWING_MODE_FULLSCREEN);

        if (!active) {
            // Guard against late boot SystemUI/DesktopDisplayModeController initialization.
            scheduleFullscreenGuards(800L, 2500L, 6000L);
        }

        persistRuntimeState();
        writeAppDesktopStateFile();
        seedDesktopTileOnceAsync();
        notifyListener(active, source, true);

        Log.i(TAG, "Initialized desktopWindowingActive=" + active
                + " source=" + source
                + " extEligible=" + extEligible
                + " bootId=" + shortBootId(mBootId));
    }

    void shutdown() {
        cancelPendingGuards();
        try {
            if (mDisplayWindowListener != null && mWindowManager != null) {
                mWindowManager.unregisterDisplayWindowListener(mDisplayWindowListener);
            }
        } catch (Throwable ignored) {
        }
        try {
            if (mInputDeviceListener != null && mContext != null) {
                InputManager im = mContext.getSystemService(InputManager.class);
                if (im != null) {
                    im.unregisterInputDeviceListener(mInputDeviceListener);
                }
            }
        } catch (Throwable ignored) {
        }
    }

    boolean isActive() {
        synchronized (mLock) {
            return mActive;
        }
    }

    String getSource() {
        synchronized (mLock) {
            return mSource;
        }
    }

    /**
     * Reconciles external display connect/disconnect transitions against the locked state machine:
     *  - External connect (extend/external_only): latches active=true and applies FREEFORM.
     *  - External disconnect: preserves active=true (keeps open floating windows on Display 0).
     */
    void onExternalDisplayState(boolean connected, String mode) {
        boolean extEligible = isExternalDesktopEligible(connected, mode);
        boolean shouldApplyFreeform = false;
        boolean shouldGuardFullscreen = false;
        boolean stateChanged = false;
        boolean activeNow;
        String sourceNow;

        synchronized (mLock) {
            boolean wasExtEligible = mExtDesktopConnected;
            mExtDesktopConnected = extEligible;

            if (extEligible && !wasExtEligible) {
                if (!mActive || !SOURCE_EXT_CONNECTED.equals(mSource)) {
                    stateChanged = true;
                }
                mActive = true;
                mSource = SOURCE_EXT_CONNECTED;
                shouldApplyFreeform = true;
            } else if (!extEligible && wasExtEligible) {
                if (mActive) {
                    // Preserve Desktop Windowing on unplug per user requirement!
                    if (!connected && SOURCE_EXT_CONNECTED.equals(mSource)) {
                        mSource = SOURCE_EXT_UNPLUGGED_KEPT;
                        stateChanged = true;
                    }
                    shouldApplyFreeform = true;
                } else {
                    shouldGuardFullscreen = true;
                }
            } else if (!mActive) {
                // While inactive, guard against WMShell flipping Display 0 on display events.
                shouldGuardFullscreen = true;
            }

            activeNow = mActive;
            sourceNow = mSource;
        }

        if (shouldApplyFreeform) {
            cancelPendingGuards();
            applyDefaultDisplayWindowingMode(WindowConfiguration.WINDOWING_MODE_FREEFORM);
        } else if (shouldGuardFullscreen) {
            enforceFullscreenIfInactive("ext_non_desktop");
            scheduleFullscreenGuards(120L, 400L, 0L);
        }

        if (stateChanged) {
            persistRuntimeState();
            writeAppDesktopStateFile();
            notifyListener(activeNow, sourceNow, true);
            Log.i(TAG, "External state transition -> active=" + activeNow
                    + " source=" + sourceNow + " connected=" + connected + " mode=" + mode);
        }
    }

    /**
     * Explicit manual toggle from Quick Settings tile, ShengExtDisplay UI, or JSON-RPC.
     */
    JSONObject setManualEnabled(boolean enabled, String caller) throws JSONException {
        String sourceNow = enabled ? SOURCE_MANUAL_ON : SOURCE_MANUAL_OFF;
        synchronized (mLock) {
            mActive = enabled;
            mSource = sourceNow;
        }

        int exitedTasks = 0;
        int enteredTaskId = -1;
        if (enabled) {
            cancelPendingGuards();
            applyDefaultDisplayWindowingMode(WindowConfiguration.WINDOWING_MODE_FREEFORM);
            enteredTaskId = enterFocusedFullscreenTaskToDesk();
        } else {
            applyDefaultDisplayWindowingMode(WindowConfiguration.WINDOWING_MODE_FULLSCREEN);
            exitedTasks = exitFreeformTasksOnDefaultDisplay();
            // Post-exit guard so input/transition callbacks cannot bounce Display 0 back to FREEFORM.
            scheduleFullscreenGuards(250L, 800L, 0L);
        }

        persistRuntimeState();
        writeAppDesktopStateFile();
        notifyListener(enabled, sourceNow, true);

        Log.i(TAG, "Manual toggle enabled=" + enabled
                + " caller=" + caller
                + " enteredTaskId=" + enteredTaskId
                + " exitedTasks=" + exitedTasks);

        JSONObject r = buildStatusJson();
        r.put("enteredTaskId", enteredTaskId);
        r.put("exitedTasks", exitedTasks);
        r.put("caller", caller != null ? caller : "unknown");
        return r;
    }

    JSONObject buildStatusJson() throws JSONException {
        JSONObject r = new JSONObject();
        boolean active;
        String source;
        boolean extConnected;
        synchronized (mLock) {
            active = mActive;
            source = mSource;
            extConnected = mExtDesktopConnected;
        }
        r.put("ok", true);
        r.put("active", active);
        r.put("source", source);
        r.put("extDesktopConnected", extConnected);
        r.put("bootId", shortBootId(mBootId));
        r.put("inputGuardActive", mInputListenerRegistered);
        r.put("displayWindowGuardActive", mDisplayWindowListenerRegistered);
        r.put("wmDisplay0Mode", getWmDisplay0WindowingMode());
        return r;
    }

    void ensureTileSeeded() {
        seedDesktopTileOnceAsync();
    }

    // ---- Internal WindowManager & Task Exit Implementation ----

    private static boolean isExternalDesktopEligible(boolean connected, String mode) {
        if (!connected) return false;
        return !"disabled".equals(mode) && !"mirror".equals(mode);
    }

    private void applyDefaultDisplayWindowingMode(int windowingMode) {
        try {
            IWindowManager wm = getWindowManager();
            if (wm == null) {
                Log.w(TAG, "IWindowManager unavailable; cannot set Display 0 mode=" + windowingMode);
                return;
            }
            wm.setWindowingMode(Display.DEFAULT_DISPLAY, windowingMode);
        } catch (Throwable t) {
            Log.w(TAG, "Failed setWindowingMode(0, " + windowingMode + ")", t);
        }
    }

    private int getWmDisplay0WindowingMode() {
        try {
            IWindowManager wm = getWindowManager();
            if (wm != null) {
                return wm.getWindowingMode(Display.DEFAULT_DISPLAY);
            }
        } catch (Throwable ignored) {
        }
        return WindowConfiguration.WINDOWING_MODE_UNDEFINED;
    }

    private IWindowManager getWindowManager() {
        if (mWindowManager == null) {
            mWindowManager = IWindowManager.Stub.asInterface(
                    ServiceManager.getService(Context.WINDOW_SERVICE));
        }
        return mWindowManager;
    }

    private void enforceFullscreenIfInactive(String reason) {
        synchronized (mLock) {
            if (mActive) {
                return;
            }
            long now = SystemClock.uptimeMillis();
            if (now - mLastEnforceMs < 25L) {
                return;
            }
            mLastEnforceMs = now;
        }
        Log.i(TAG, "Guard enforcing FULLSCREEN on Display 0 (" + reason + ")");
        applyDefaultDisplayWindowingMode(WindowConfiguration.WINDOWING_MODE_FULLSCREEN);
    }

    private void registerDisplayWindowGuard() {
        if (mDisplayWindowListenerRegistered) return;
        try {
            IWindowManager wm = getWindowManager();
            if (wm == null) return;
            mDisplayWindowListener = new IDisplayWindowListener.Stub() {
                @Override
                public void onDisplayAdded(int displayId) {
                    onDisplayEventMutated("display_added:" + displayId);
                }

                @Override
                public void onDisplayConfigurationChanged(int displayId, Configuration newConfig) {
                    if (displayId != Display.DEFAULT_DISPLAY || newConfig == null) return;
                    int mode = newConfig.windowConfiguration.getWindowingMode();
                    if (mode == WindowConfiguration.WINDOWING_MODE_FREEFORM) {
                        synchronized (mLock) {
                            if (mActive) return;
                        }
                        // Something flipped Display 0 to FREEFORM while disabled; revert now.
                        mWorkPool.execute(() -> enforceFullscreenIfInactive("display_config_freeform"));
                        scheduleFullscreenGuards(60L, 220L, 0L);
                    }
                }

                @Override
                public void onDisplayRemoved(int displayId) {
                    if (displayId != Display.DEFAULT_DISPLAY) {
                        onDisplayEventMutated("display_removed:" + displayId);
                    }
                }

                @Override
                public void onFixedRotationStarted(int displayId, int newRotation) {}

                @Override
                public void onFixedRotationFinished(int displayId) {}

                @Override
                public void onKeepClearAreasChanged(
                        int displayId, List<Rect> restricted, List<Rect> unrestricted) {}

                @Override
                public void onDesktopModeEligibleChanged(int displayId) {
                    if (displayId != Display.DEFAULT_DISPLAY) {
                        onDisplayEventMutated("desktop_eligible:" + displayId);
                    }
                }

                @Override
                public void onDisplayAddSystemDecorations(int displayId) {}

                @Override
                public void onDisplayRemoveSystemDecorations(int displayId) {}

                @Override
                public void onDisplayAnimationsDisabledChanged(int displayId, boolean disabled) {}
            };
            wm.registerDisplayWindowListener(mDisplayWindowListener);
            mDisplayWindowListenerRegistered = true;
            Log.i(TAG, "Registered IDisplayWindowListener fullscreen guard");
        } catch (Throwable t) {
            Log.w(TAG, "Failed registering IDisplayWindowListener guard", t);
        }
    }

    private void onDisplayEventMutated(String reason) {
        synchronized (mLock) {
            if (mActive) {
                return;
            }
        }
        // DesktopDisplayEventHandler triggers updateDefaultDisplayWindowingMode() on display
        // add/remove/eligibility changes (including virtual/mirror displays). If this is a real
        // desktop-capable external display, onExternalDisplayState(true, ...) cancels these
        // guards within a few milliseconds.
        scheduleFullscreenGuards(80L, 250L, 650L);
    }

    private void primeInputDeviceCache(InputManager im) {
        if (im == null) return;
        try {
            int[] ids = im.getInputDeviceIds();
            if (ids != null) {
                for (int id : ids) {
                    // InputManagerGlobal only dispatches onInputDeviceChanged when the cached
                    // InputDevice entry is non-null (and clears it to null after each change).
                    im.getInputDevice(id);
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private void scheduleFullscreenGuards(long delay1Ms, long delay2Ms, long delay3Ms) {
        synchronized (mLock) {
            if (mActive) {
                return;
            }
            cancelPendingGuardsLocked();
            if (delay1Ms > 0) {
                final String reason1 = "guard_" + delay1Ms + "ms";
                mGuardFast = mScheduler.schedule(
                        () -> enforceFullscreenIfInactive(reason1),
                        delay1Ms,
                        TimeUnit.MILLISECONDS);
            }
            if (delay2Ms > 0) {
                final String reason2 = "guard_" + delay2Ms + "ms";
                mGuardMid = mScheduler.schedule(
                        () -> enforceFullscreenIfInactive(reason2),
                        delay2Ms,
                        TimeUnit.MILLISECONDS);
            }
            if (delay3Ms > 0) {
                final String reason3 = "guard_" + delay3Ms + "ms";
                mGuardSlow = mScheduler.schedule(
                        () -> enforceFullscreenIfInactive(reason3),
                        delay3Ms,
                        TimeUnit.MILLISECONDS);
            }
        }
    }

    private void cancelPendingGuards() {
        synchronized (mLock) {
            cancelPendingGuardsLocked();
        }
    }

    private void cancelPendingGuardsLocked() {
        if (mGuardFast != null) {
            mGuardFast.cancel(false);
            mGuardFast = null;
        }
        if (mGuardMid != null) {
            mGuardMid.cancel(false);
            mGuardMid = null;
        }
        if (mGuardSlow != null) {
            mGuardSlow.cancel(false);
            mGuardSlow = null;
        }
    }

    private void registerInputDeviceGuard() {
        if (mInputListenerRegistered) return;
        // Prefer direct IInputDevicesChangedListener so we receive every InputReader device
        // generation bump (including POINTER_CAPTURE transitions) without InputManagerGlobal's
        // client-side SparseArray null-cache filtering.
        try {
            IInputManager rawIm = IInputManager.Stub.asInterface(
                    ServiceManager.getService(Context.INPUT_SERVICE));
            if (rawIm != null) {
                mRawInputListener = new IInputDevicesChangedListener.Stub() {
                    @Override
                    public void onInputDevicesChanged(int[] deviceIdAndGeneration) {
                        onInputDevicesMutated("raw_input_changed");
                    }
                };
                rawIm.registerInputDevicesChangedListener(mRawInputListener);
                mInputListenerRegistered = true;
                Log.i(TAG, "Registered raw IInputDevicesChangedListener fullscreen guard");
                return;
            }
        } catch (Throwable t) {
            Log.w(TAG, "Direct IInputDevicesChangedListener failed; falling back to InputManager", t);
        }

        try {
            InputManager im = mContext != null ? mContext.getSystemService(InputManager.class) : null;
            if (im != null) {
                mInputDeviceListener = new InputManager.InputDeviceListener() {
                    @Override
                    public void onInputDeviceAdded(int deviceId) {
                        im.getInputDevice(deviceId);
                        onInputDevicesMutated("added:" + deviceId);
                    }

                    @Override
                    public void onInputDeviceRemoved(int deviceId) {
                        onInputDevicesMutated("removed:" + deviceId);
                    }

                    @Override
                    public void onInputDeviceChanged(int deviceId) {
                        im.getInputDevice(deviceId);
                        onInputDevicesMutated("changed:" + deviceId);
                    }
                };
                im.registerInputDeviceListener(mInputDeviceListener, new Handler(Looper.getMainLooper()));
                primeInputDeviceCache(im);
                mInputListenerRegistered = true;
                Log.i(TAG, "Registered InputManager.InputDeviceListener fullscreen guard (cache primed)");
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed registering InputManager.InputDeviceListener", t);
        }
    }

    private void onInputDevicesMutated(String reason) {
        synchronized (mLock) {
            if (mActive) {
                return;
            }
        }
        // DesktopDisplayModeController reacts on WMShell main thread and submits a WCT;
        // enforce FULLSCREEN across short debounced checkpoints so we win cleanly after WCT lands.
        scheduleFullscreenGuards(80L, 250L, 650L);
    }

    /**
     * Cleanly moves all currently visible freeform app windows on Display 0 out of their Desks
     * into Fullscreen mode, preserving the previously top-most window on top.
     */
    private int exitFreeformTasksOnDefaultDisplay() {
        List<Integer> freeformTaskIds = new ArrayList<>();
        boolean desktopWallpaperVisible = false;

        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                Set<Integer> seen = new LinkedHashSet<>();
                List<ActivityManager.RunningTaskInfo> tasks =
                        atm.getTasks(64, false, false, Display.DEFAULT_DISPLAY);
                if (tasks != null) {
                    for (ActivityManager.RunningTaskInfo t : tasks) {
                        if (t == null || t.displayId != Display.DEFAULT_DISPLAY) continue;
                        if (isDesktopWallpaperComponent(t.topActivity)) {
                            if (t.isVisible()) {
                                desktopWallpaperVisible = true;
                            }
                            continue;
                        }
                        if (t.getActivityType() != WindowConfiguration.ACTIVITY_TYPE_STANDARD) {
                            continue;
                        }
                        if (t.topActivity == null || !t.isVisible()) {
                            continue;
                        }
                        if (DESKTOP_WALLPAPER_PKG.equals(t.topActivity.getPackageName())) {
                            continue;
                        }
                        if (t.getWindowingMode() == WindowConfiguration.WINDOWING_MODE_FREEFORM) {
                            if (seen.add(t.taskId)) {
                                freeformTaskIds.add(t.taskId);
                            }
                        }
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed enumerating Display 0 freeform tasks", t);
        }

        // Reverse order (bottom-to-top) so the top-most/focused window moves to fullscreen LAST
        // and ends up on top cleanly.
        Collections.reverse(freeformTaskIds);

        int moved = 0;
        for (int i = 0; i < freeformTaskIds.size(); i++) {
            int taskId = freeformTaskIds.get(i);
            if (runCmd(2000L, "/system/bin/cmd", "window", "shell",
                    "desktopmode", "moveTaskOutOfDesk", String.valueOf(taskId))) {
                moved++;
                if (i + 1 < freeformTaskIds.size()) {
                    try {
                        Thread.sleep(120L);
                    } catch (InterruptedException ignored) {
                        Thread.currentThread().interrupt();
                        break;
                    }
                }
            }
        }

        // If an empty Desk (DesktopWallpaperActivity) was visible with no standard app tasks,
        // return to Home on Display 0 to deactivate the empty desk cleanly.
        if (moved == 0 && desktopWallpaperVisible && mContext != null) {
            try {
                Intent home = new Intent(Intent.ACTION_MAIN);
                home.addCategory(Intent.CATEGORY_HOME);
                home.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                ActivityOptions opts = ActivityOptions.makeBasic();
                opts.setLaunchDisplayId(Display.DEFAULT_DISPLAY);
                mContext.startActivity(home, opts.toBundle());
                Log.i(TAG, "Dismissed empty active desk on Display 0 via HOME intent");
            } catch (Throwable t) {
                Log.w(TAG, "Failed launching HOME to dismiss empty desk", t);
            }
        }

        return moved;
    }

    /**
     * When the user explicitly toggles Desktop Windowing ON while viewing a normal fullscreen
     * Android app (e.g. ShengExtDisplay UI or Settings via QS tile), immediately float that
     * focused task into Display 0's Desk so the toggle gives instant visual feedback and
     * activates the Desk for subsequent launches. Leaves Home and Linux VM DisplayActivity alone.
     */
    private int enterFocusedFullscreenTaskToDesk() {
        int targetTaskId = -1;
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                List<ActivityManager.RunningTaskInfo> tasks =
                        atm.getTasks(16, false, false, Display.DEFAULT_DISPLAY);
                if (tasks != null) {
                    for (ActivityManager.RunningTaskInfo t : tasks) {
                        if (t == null || t.displayId != Display.DEFAULT_DISPLAY || !t.isVisible()) {
                            continue;
                        }
                        int actType = t.getActivityType();
                        if (actType == WindowConfiguration.ACTIVITY_TYPE_HOME
                                || actType == WindowConfiguration.ACTIVITY_TYPE_RECENTS) {
                            // User is on Home/Overview: keep Home clean in desktop-first mode.
                            return -1;
                        }
                        if (actType != WindowConfiguration.ACTIVITY_TYPE_STANDARD
                                || t.topActivity == null) {
                            continue;
                        }
                        String pkg = t.topActivity.getPackageName();
                        if (DESKTOP_WALLPAPER_PKG.equals(pkg) || LINUX_VM_PKG.equals(pkg)) {
                            return -1;
                        }
                        if (t.getWindowingMode() == WindowConfiguration.WINDOWING_MODE_FREEFORM) {
                            return -1;
                        }
                        if (t.getWindowingMode() == WindowConfiguration.WINDOWING_MODE_FULLSCREEN) {
                            targetTaskId = t.taskId;
                            break;
                        }
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed inspecting top task for desktop entry", t);
            return -1;
        }

        if (targetTaskId < 0) {
            return -1;
        }

        int deskId = findOrCreateDefaultDeskId();
        if (deskId < 0) {
            Log.w(TAG, "No Desk ID available on Display 0; keeping TDA in FREEFORM only");
            return -1;
        }

        if (runCmd(2000L, "/system/bin/cmd", "window", "shell",
                "desktopmode", "moveTaskToDesk",
                String.valueOf(targetTaskId), String.valueOf(deskId))) {
            Log.i(TAG, "Moved focused fullscreen task #" + targetTaskId + " into Desk #" + deskId);
            return targetTaskId;
        }
        return -1;
    }

    private int findOrCreateDefaultDeskId() {
        int deskId = parseDefaultDisplayDeskId();
        if (deskId >= 0) {
            return deskId;
        }
        if (runCmd(2000L, "/system/bin/cmd", "window", "shell", "desktopmode", "createDesk", "0")) {
            try {
                Thread.sleep(150L);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            return parseDefaultDisplayDeskId();
        }
        return -1;
    }

    private int parseDefaultDisplayDeskId() {
        String dump = runCmdCapture(3000L, "/system/bin/dumpsys", "activity", "service",
                "com.android.systemui/.SystemUIService", "WMShell");
        if (dump == null || dump.isEmpty()) {
            return -1;
        }
        boolean inRepo = false;
        boolean inDisplay0 = false;
        int firstDeskId = -1;
        for (String raw : dump.split("\n")) {
            String line = raw.trim();
            if (!inRepo) {
                if ("DesktopRepository".equals(line)) {
                    inRepo = true;
                }
                continue;
            }
            if (!inDisplay0) {
                if ("Display #0:".equals(line)) {
                    inDisplay0 = true;
                }
                continue;
            }
            if (line.startsWith("Display #") && !"Display #0:".equals(line)) {
                break;
            }
            if (line.startsWith("activeDesk=")) {
                String val = line.substring("activeDesk=".length()).trim();
                if (!val.isEmpty() && !"null".equals(val)) {
                    try {
                        return Integer.parseInt(val);
                    } catch (NumberFormatException ignored) {
                    }
                }
            }
            if (firstDeskId < 0 && line.startsWith("Desk #") && line.endsWith(":")) {
                String num = line.substring("Desk #".length(), line.length() - 1).trim();
                try {
                    firstDeskId = Integer.parseInt(num);
                } catch (NumberFormatException ignored) {
                }
            }
        }
        return firstDeskId;
    }

    private static boolean isDesktopWallpaperComponent(ComponentName cn) {
        return cn != null
                && DESKTOP_WALLPAPER_PKG.equals(cn.getPackageName())
                && DESKTOP_WALLPAPER_CLS.equals(cn.getClassName());
    }

    // ---- Per-Boot Runtime File, App State File & One-Time QS Tile Seeding ----

    private static final class RuntimeState {
        final boolean active;
        final String source;

        RuntimeState(boolean active, String source) {
            this.active = active;
            this.source = source;
        }
    }

    private RuntimeState loadSameBootRuntimeState() {
        Path p = Paths.get(RUNTIME_FILE);
        if (!Files.isRegularFile(p) || mBootId.isEmpty()) {
            return null;
        }
        try {
            String savedBootId = "";
            boolean active = false;
            String source = SOURCE_BOOT_DEFAULT;
            for (String raw : Files.readAllLines(p, StandardCharsets.UTF_8)) {
                int eq = raw.indexOf('=');
                if (eq <= 0) continue;
                String k = raw.substring(0, eq).trim();
                String v = raw.substring(eq + 1).trim();
                if ("boot_id".equals(k)) {
                    savedBootId = v;
                } else if ("active".equals(k)) {
                    active = "1".equals(v) || "true".equalsIgnoreCase(v);
                } else if ("source".equals(k) && !v.isEmpty()) {
                    source = v;
                }
            }
            if (mBootId.equals(savedBootId)) {
                return new RuntimeState(active, source);
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed reading " + RUNTIME_FILE, t);
        }
        return null;
    }

    private void persistRuntimeState() {
        boolean active;
        String source;
        synchronized (mLock) {
            active = mActive;
            source = mSource;
        }
        String content = "boot_id=" + mBootId + "\n"
                + "active=" + (active ? "1" : "0") + "\n"
                + "source=" + source + "\n"
                + "ts=" + (System.currentTimeMillis() / 1000L) + "\n";
        synchronized (mIoLock) {
            try {
                Path dir = Paths.get(CFG_DIR);
                if (!Files.isDirectory(dir)) {
                    Files.createDirectories(dir);
                }
                Path tmp = Paths.get(RUNTIME_FILE + ".tmp");
                Path dst = Paths.get(RUNTIME_FILE);
                Files.writeString(tmp, content, StandardCharsets.UTF_8);
                try {
                    Os.chmod(tmp.toString(), 0644);
                } catch (Exception ignored) {
                }
                Files.move(tmp, dst,
                        StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
            } catch (Throwable t) {
                Log.w(TAG, "Failed writing " + RUNTIME_FILE, t);
            }
        }
    }

    void writeAppDesktopStateFile() {
        File appDir = new File("/data/user/0/" + APP_PKG);
        if (!appDir.isDirectory()) {
            return;
        }
        boolean active;
        String source;
        boolean extConnected;
        synchronized (mLock) {
            active = mActive;
            source = mSource;
            extConnected = mExtDesktopConnected;
        }
        String content = "boot_id=" + mBootId + "\n"
                + "active=" + (active ? "1" : "0") + "\n"
                + "source=" + source + "\n"
                + "ext_desktop_connected=" + (extConnected ? "1" : "0") + "\n"
                + "ts=" + (System.currentTimeMillis() / 1000L) + "\n";
        synchronized (mIoLock) {
            try {
                int appUid = Os.stat(appDir.getPath()).st_uid;
                String appCtx = SELinux.getFileContext(appDir.getPath());
                File filesDir = new File(APP_FILES_DIR);
                if (!filesDir.isDirectory()) {
                    filesDir.mkdirs();
                    Os.chown(filesDir.getPath(), appUid, appUid);
                    Os.chmod(filesDir.getPath(), 0700);
                    if (appCtx != null && !appCtx.isEmpty()) {
                        SELinux.setFileContext(filesDir.getPath(), appCtx);
                    }
                }
                Path tmp = Paths.get(APP_DESKTOP_STATE_FILE + ".tmp");
                Path dst = Paths.get(APP_DESKTOP_STATE_FILE);
                Files.writeString(tmp, content, StandardCharsets.UTF_8);
                Os.chown(tmp.toString(), appUid, appUid);
                Os.chmod(tmp.toString(), 0600);
                if (appCtx != null && !appCtx.isEmpty()) {
                    SELinux.setFileContext(tmp.toString(), appCtx);
                }
                Files.move(tmp, dst,
                        StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
            } catch (Throwable t) {
                Log.w(TAG, "Failed writing " + APP_DESKTOP_STATE_FILE, t);
            }
        }
    }

    private void seedDesktopTileOnceAsync() {
        if (new File(TILE_SEEDED_FILE).exists()) {
            return;
        }
        mWorkPool.execute(this::seedDesktopTileOnce);
    }

    private void seedDesktopTileOnce() {
        synchronized (mIoLock) {
            if (new File(TILE_SEEDED_FILE).exists() || mContext == null) {
                return;
            }
            try {
                ComponentName tileCn = new ComponentName(APP_PKG, DESKTOP_TILE_CLS);
                mContext.getPackageManager().getServiceInfo(tileCn, PackageManager.MATCH_DISABLED_COMPONENTS);
            } catch (Throwable notInstalledYet) {
                return;
            }
            try {
                String tiles = runCmdCapture(3000L,
                        "/system/bin/settings", "get", "secure", "sysui_qs_tiles");
                boolean present = tiles != null && tiles.contains("DesktopModeTileService");
                if (!present) {
                    boolean added = runCmd(3000L, "/system/bin/cmd", "statusbar", "add-tile",
                            APP_PKG + "/.DesktopModeTileService");
                    if (!added) {
                        Log.w(TAG, "cmd statusbar add-tile returned non-zero for " + DESKTOP_TILE_CLS);
                        return;
                    }
                    Log.i(TAG, "Seeded Quick Settings tile " + DESKTOP_TILE_CLS);
                }
                Path dir = Paths.get(CFG_DIR);
                if (!Files.isDirectory(dir)) {
                    Files.createDirectories(dir);
                }
                Files.writeString(Paths.get(TILE_SEEDED_FILE), "1\n", StandardCharsets.UTF_8);
            } catch (Throwable t) {
                Log.w(TAG, "Failed seeding DesktopModeTileService QS tile", t);
            }
        }
    }

    private void notifyListener(boolean active, String source, boolean broadcast) {
        if (mListener != null) {
            try {
                mListener.onDesktopWindowingStateChanged(active, source, broadcast);
            } catch (Throwable t) {
                Log.w(TAG, "StateListener threw", t);
            }
        }
    }

    private static String readBootId() {
        try {
            return Files.readString(Paths.get(BOOT_ID_PATH), StandardCharsets.UTF_8).trim();
        } catch (Throwable t) {
            return "";
        }
    }

    private static String shortBootId(String id) {
        if (id == null || id.isEmpty()) return "";
        return id.length() > 8 ? id.substring(0, 8) : id;
    }

    private static boolean runCmd(long timeoutMs, String... argv) {
        java.lang.Process proc = null;
        try {
            ProcessBuilder pb = new ProcessBuilder(argv);
            pb.redirectErrorStream(true);
            proc = pb.start();
            try (BufferedReader br = new BufferedReader(
                    new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
                while (br.readLine() != null) {
                    // drain pipe
                }
            }
            boolean finished = proc.waitFor(timeoutMs, TimeUnit.MILLISECONDS);
            if (!finished) {
                proc.destroyForcibly();
                return false;
            }
            return proc.exitValue() == 0;
        } catch (Throwable t) {
            Log.w(TAG, "Command failed: " + (argv.length > 0 ? argv[0] : ""), t);
            return false;
        } finally {
            if (proc != null) {
                proc.destroy();
            }
        }
    }

    private static String runCmdCapture(long timeoutMs, String... argv) {
        java.lang.Process proc = null;
        try {
            ProcessBuilder pb = new ProcessBuilder(argv);
            pb.redirectErrorStream(true);
            proc = pb.start();
            StringBuilder out = new StringBuilder();
            try (BufferedReader br = new BufferedReader(
                    new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = br.readLine()) != null) {
                    if (out.length() > 0) out.append('\n');
                    out.append(line);
                }
            }
            boolean finished = proc.waitFor(timeoutMs, TimeUnit.MILLISECONDS);
            if (!finished) {
                proc.destroyForcibly();
                return null;
            }
            return proc.exitValue() == 0 ? out.toString() : null;
        } catch (Throwable t) {
            Log.w(TAG, "Command capture failed: " + (argv.length > 0 ? argv[0] : ""), t);
            return null;
        } finally {
            if (proc != null) {
                proc.destroy();
            }
        }
    }
}
