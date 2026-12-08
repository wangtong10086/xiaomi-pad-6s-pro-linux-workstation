package com.xiaomi.sheng.extdisplay;

import android.content.Context;
import android.hardware.display.DisplayManager;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.Display;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class StateStore {
    public static final String MODE_MIRROR = "mirror";
    public static final String MODE_EXTEND = "extend";
    public static final String MODE_EXTERNAL_ONLY = "external_only";
    public static final String MODE_DISABLED = "disabled";

    public static final String[] MODES = {
            MODE_MIRROR,
            MODE_EXTEND,
            MODE_EXTERNAL_ONLY,
            MODE_DISABLED
    };

    public static final String PRIMARY_INTERNAL = "internal";
    public static final String PRIMARY_EXTERNAL = "external";

    public static final String TARGET_MODE_AUTO = "auto";

    public static final String BACKEND_DDC = "ddc";
    public static final String BACKEND_HWC = "hwc";

    public static final int EXT_BRIGHTNESS_MIN = 10;
    public static final int EXT_BRIGHTNESS_MAX = 100;

    public static final String ACTION_STATE_CHANGED =
            "com.xiaomi.sheng.extdisplay.ACTION_STATE_CHANGED";
    public static final String ACTION_DESKTOP_MODE_CHANGED =
            "com.xiaomi.sheng.extdisplay.ACTION_DESKTOP_MODE_CHANGED";
    public static final String ACTION_SET_MODE =
            "com.xiaomi.sheng.extdisplay.ACTION_SET_MODE";
    public static final String ACTION_WIN_P =
            "com.xiaomi.sheng.extdisplay.ACTION_WIN_P";
    public static final String ACTION_SHOW_OSD =
            "com.xiaomi.sheng.extdisplay.ACTION_SHOW_OSD";
    public static final String ACTION_HIDE_OSD =
            "com.xiaomi.sheng.extdisplay.ACTION_HIDE_OSD";

    public static final String DESKTOP_SOURCE_BOOT_DEFAULT = "boot_default";
    public static final String DESKTOP_SOURCE_EXT_CONNECTED = "ext_connected";
    public static final String DESKTOP_SOURCE_EXT_UNPLUGGED_KEPT = "ext_unplugged_kept";
    public static final String DESKTOP_SOURCE_MANUAL_ON = "manual_on";
    public static final String DESKTOP_SOURCE_MANUAL_OFF = "manual_off";

    public static final String OSD_TYPE_BRIGHTNESS = "brightness";
    public static final String OSD_TYPE_VOLUME = "volume";
    public static final String OSD_TARGET_EXTERNAL = "external";
    public static final String OSD_TARGET_INTERNAL = "internal";

    private static final ExecutorService sFastIoExecutor =
            Executors.newSingleThreadExecutor(r -> {
                Thread t = new Thread(r, "ExtDisplayFastIo");
                t.setDaemon(true);
                return t;
            });

    public static final class OutputMode {
        public final int width;
        public final int height;
        public final int hz;

        public OutputMode(int width, int height, int hz) {
            this.width = width;
            this.height = height;
            this.hz = hz;
        }

        public String resKey() {
            return width + "x" + height;
        }

        public String specKey() {
            return width + "x" + height + "@" + hz;
        }

        public String displayResLabel() {
            return width + "×" + height;
        }

        public String displayFullLabel() {
            return width + "×" + height + " · " + hz + "Hz";
        }
    }

    public static final class DisplayState {
        public boolean connected;
        public String mode = MODE_EXTEND;
        public String freq = "";
        public String targetMode = TARGET_MODE_AUTO;
        public final List<OutputMode> supportedModes = new ArrayList<>();
        public String primary = PRIMARY_INTERNAL;
        public int primaryDisplayId = Display.DEFAULT_DISPLAY;
        public int extBrightness = 100;
        public String extBrightnessBackend = BACKEND_HWC;
        public boolean linuxForeground;
        public boolean desktopWindowing;
        public String desktopSource = DESKTOP_SOURCE_BOOT_DEFAULT;
        public String extId = "";
        public String name = "";
        public String res = "";
        public String hz = "";
        public boolean internalOff;
        public long ts;
    }

    private StateStore() {}

    public static Display findExternalDisplay(Context ctx) {
        if (ctx == null) return null;
        DisplayManager dm = ctx.getSystemService(DisplayManager.class);
        if (dm == null) return null;
        for (Display d : dm.getDisplays()) {
            if (d.getDisplayId() != Display.DEFAULT_DISPLAY
                    && (d.getFlags() & Display.FLAG_PRIVATE) == 0) {
                return d;
            }
        }
        return null;
    }

    public static boolean hasActiveExternalDisplay(Context ctx) {
        return findExternalDisplay(ctx) != null;
    }

    public static DisplayState readState(Context ctx) {
        DisplayState s = new DisplayState();
        File f = new File(ctx.getFilesDir(), "state");
        Map<String, String> kv = new HashMap<>();
        boolean fileExists = f.exists() && f.canRead();
        if (fileExists) {
            try (BufferedReader br = new BufferedReader(new FileReader(f))) {
                String line;
                while ((line = br.readLine()) != null) {
                    int eq = line.indexOf('=');
                    if (eq > 0) {
                        kv.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
                    }
                }
            } catch (Exception ignored) {
            }
        }

        Display extDisplay = findExternalDisplay(ctx);
        long bootWallMs = System.currentTimeMillis() - SystemClock.elapsedRealtime();
        boolean stateFreshThisBoot = fileExists && f.lastModified() >= (bootWallMs - 5000L);

        if (!kv.isEmpty()) {
            String m = kv.get("mode");
            if (isValidMode(m)) s.mode = m;
            String fr = kv.get("freq");
            if (isValidFreq(fr)) s.freq = fr;
            String tm = normalizeTargetMode(kv.get("target_mode"));
            if (tm != null) {
                s.targetMode = tm;
            }
            String sm = kv.get("supported_modes");
            if (sm != null && !sm.isEmpty()) {
                s.supportedModes.addAll(parseSupportedModes(sm));
            }
            String pri = kv.get("primary");
            if (isValidPrimary(pri)) s.primary = pri;
            try {
                String pid = kv.get("primary_display_id");
                if (pid != null && !pid.isEmpty()) {
                    s.primaryDisplayId = Integer.parseInt(pid);
                }
            } catch (Exception ignored) {
            }
            try {
                String br = kv.get("ext_brightness");
                if (br != null && !br.isEmpty()) {
                    s.extBrightness = clampBrightness(Integer.parseInt(br));
                }
            } catch (Exception ignored) {
            }
            String backend = kv.get("ext_brightness_backend");
            if (backend != null && !backend.isEmpty()) {
                s.extBrightnessBackend = normalizeBackend(backend);
            }
            s.linuxForeground = "1".equals(kv.get("linux_foreground"))
                    || "true".equalsIgnoreCase(kv.get("linux_foreground"));
            String eid = kv.get("ext_id");
            if (eid != null) s.extId = eid;
            String nm = kv.get("name");
            if (nm != null) s.name = nm;
            String r = kv.get("res");
            if (r != null && !r.isEmpty()) s.res = r;
            String hz = kv.get("hz");
            if (hz != null && !hz.isEmpty()) s.hz = hz;
            s.internalOff = "1".equals(kv.get("internal_off"));
            try {
                String ts = kv.get("ts");
                if (ts != null) s.ts = Long.parseLong(ts);
            } catch (Exception ignored) {
            }

            boolean fileConnected = "1".equals(kv.get("connected"));
            if (!fileConnected) {
                s.connected = false;
                s.internalOff = false;
                s.primaryDisplayId = Display.DEFAULT_DISPLAY;
                s.supportedModes.clear();
            } else if (extDisplay != null) {
                s.connected = true;
                fillFromDisplayIfMissing(s, extDisplay);
            } else if (MODE_DISABLED.equals(s.mode) && stateFreshThisBoot) {
                // External display is physically connected over DP, but logical output is disabled
                s.connected = true;
            } else {
                // Stale state file (e.g. unplugged or leftover from previous boot)
                s.connected = false;
                s.internalOff = false;
                s.primaryDisplayId = Display.DEFAULT_DISPLAY;
                s.supportedModes.clear();
            }
        } else if (extDisplay != null) {
            s.connected = true;
            fillFromDisplayIfMissing(s, extDisplay);
        } else {
            s.connected = false;
        }

        readDesktopStateInto(ctx, s, kv, bootWallMs, stateFreshThisBoot);
        return s;
    }

    private static void readDesktopStateInto(
            Context ctx,
            DisplayState s,
            Map<String, String> stateKv,
            long bootWallMs,
            boolean stateFreshThisBoot) {
        String curBootId = readCurrentBootId();
        File df = new File(ctx.getFilesDir(), "desktop_state");
        if (df.isFile() && df.canRead()) {
            Map<String, String> dkv = new HashMap<>();
            try (BufferedReader br = new BufferedReader(new FileReader(df))) {
                String line;
                while ((line = br.readLine()) != null) {
                    int eq = line.indexOf('=');
                    if (eq > 0) {
                        dkv.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
                    }
                }
            } catch (Exception ignored) {
            }
            String fileBootId = dkv.get("boot_id");
            boolean sameBoot;
            if (!curBootId.isEmpty() && fileBootId != null && !fileBootId.isEmpty()) {
                sameBoot = curBootId.equals(fileBootId);
            } else {
                sameBoot = df.lastModified() >= (bootWallMs - 5000L);
            }
            if (sameBoot && dkv.containsKey("active")) {
                s.desktopWindowing = "1".equals(dkv.get("active"))
                        || "true".equalsIgnoreCase(dkv.get("active"));
                String src = dkv.get("source");
                s.desktopSource = (src != null && !src.isEmpty()) ? src : DESKTOP_SOURCE_BOOT_DEFAULT;
                return;
            }
        }

        if (stateFreshThisBoot && stateKv != null && stateKv.containsKey("desktop_windowing")) {
            s.desktopWindowing = "1".equals(stateKv.get("desktop_windowing"))
                    || "true".equalsIgnoreCase(stateKv.get("desktop_windowing"));
            String src = stateKv.get("desktop_source");
            s.desktopSource = (src != null && !src.isEmpty()) ? src : DESKTOP_SOURCE_BOOT_DEFAULT;
            return;
        }

        // Default on fresh boot: ON only if an external display is connected in desktop-capable mode
        boolean extDesktop = s.connected && !MODE_DISABLED.equals(s.mode) && !MODE_MIRROR.equals(s.mode);
        s.desktopWindowing = extDesktop;
        s.desktopSource = extDesktop ? DESKTOP_SOURCE_EXT_CONNECTED : DESKTOP_SOURCE_BOOT_DEFAULT;
    }

    private static String readCurrentBootId() {
        try (BufferedReader br = new BufferedReader(new FileReader("/proc/sys/kernel/random/boot_id"))) {
            String line = br.readLine();
            return line != null ? line.trim() : "";
        } catch (Exception ignored) {
            return "";
        }
    }

    private static void fillFromDisplayIfMissing(DisplayState s, Display d) {
        if (s.name == null || s.name.isEmpty()) {
            s.name = d.getName() != null ? d.getName() : "外接显示器";
        }
        if (s.extId == null || s.extId.isEmpty()) {
            s.extId = String.valueOf(d.getDisplayId());
        }
        Display.Mode dm = d.getMode();
        if (dm != null) {
            int pw = dm.getPhysicalWidth();
            int ph = dm.getPhysicalHeight();
            int rhz = Math.round(dm.getRefreshRate());
            if (pw > 0 && ph > 0) {
                s.res = pw + "x" + ph;
            }
            if (rhz > 0) {
                s.hz = String.valueOf(rhz);
            }
        }
        if (s.supportedModes.isEmpty()) {
            s.supportedModes.addAll(enumerateDisplayModes(d));
        }
        // Ensure active live mode is represented even if state file lagged
        if (s.res != null && !s.res.isEmpty() && s.hz != null && !s.hz.isEmpty()) {
            OutputMode active = parseOutputMode(s.res + "@" + s.hz);
            if (active != null) {
                boolean found = false;
                for (OutputMode m : s.supportedModes) {
                    if (m.width == active.width && m.height == active.height && m.hz == active.hz) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    s.supportedModes.add(active);
                    sortOutputModes(s.supportedModes);
                }
            }
        }
    }

    public static List<OutputMode> enumerateDisplayModes(Display d) {
        List<OutputMode> out = new ArrayList<>();
        if (d == null) return out;
        Display.Mode[] modes;
        try {
            modes = d.getSupportedModes();
        } catch (Exception ignored) {
            return out;
        }
        if (modes == null) return out;

        Map<String, OutputMode> dedup = new LinkedHashMap<>();
        for (Display.Mode m : modes) {
            if (m == null) continue;
            if (isSyntheticMode(m)) continue;
            int w = m.getPhysicalWidth();
            int h = m.getPhysicalHeight();
            int hz = Math.round(m.getRefreshRate());
            if (w < 320 || h < 200 || hz < 20 || hz > 600) continue;
            OutputMode om = new OutputMode(w, h, hz);
            dedup.putIfAbsent(om.specKey(), om);
        }
        out.addAll(dedup.values());
        sortOutputModes(out);
        return out;
    }

    private static boolean isSyntheticMode(Display.Mode m) {
        String s = m.toString();
        if (s == null) return false;
        if (s.contains("FLAG_ARR_RENDER_RATE")) {
            return true;
        }
        int idx = s.indexOf("parentModeId=");
        if (idx >= 0) {
            int start = idx + "parentModeId=".length();
            int end = start;
            while (end < s.length()) {
                char ch = s.charAt(end);
                if ((ch >= '0' && ch <= '9') || (end == start && ch == '-')) {
                    end++;
                } else {
                    break;
                }
            }
            if (end > start) {
                String val = s.substring(start, end);
                if (!"-1".equals(val)) {
                    return true;
                }
            }
        }
        return false;
    }

    public static List<OutputMode> parseSupportedModes(String csv) {
        List<OutputMode> out = new ArrayList<>();
        if (csv == null || csv.isEmpty()) return out;
        Map<String, OutputMode> dedup = new LinkedHashMap<>();
        String[] parts = csv.split(",");
        for (String part : parts) {
            OutputMode m = parseOutputMode(part);
            if (m != null) {
                dedup.putIfAbsent(m.specKey(), m);
            }
        }
        out.addAll(dedup.values());
        sortOutputModes(out);
        return out;
    }

    public static void sortOutputModes(List<OutputMode> modes) {
        Collections.sort(modes, new Comparator<OutputMode>() {
            @Override
            public int compare(OutputMode a, OutputMode b) {
                long areaA = (long) a.width * (long) a.height;
                long areaB = (long) b.width * (long) b.height;
                if (areaA != areaB) return Long.compare(areaB, areaA);
                if (a.width != b.width) return Integer.compare(b.width, a.width);
                if (a.height != b.height) return Integer.compare(b.height, a.height);
                return Integer.compare(b.hz, a.hz);
            }
        });
    }

    public static OutputMode parseOutputMode(String raw) {
        if (raw == null) return null;
        String s = raw.trim();
        if (s.isEmpty()) return null;
        if (s.endsWith("Hz") || s.endsWith("hz") || s.endsWith("HZ")) {
            s = s.substring(0, s.length() - 2).trim();
        }
        int at = s.indexOf('@');
        if (at <= 0 || at >= s.length() - 1) return null;
        String resPart = s.substring(0, at).trim().replace('×', 'x').replace('X', 'x');
        String hzPart = s.substring(at + 1).trim();
        int x = resPart.indexOf('x');
        if (x <= 0 || x >= resPart.length() - 1) return null;
        try {
            int w = Integer.parseInt(resPart.substring(0, x).trim());
            int h = Integer.parseInt(resPart.substring(x + 1).trim());
            int hz = Math.round(Float.parseFloat(hzPart));
            if (w < 320 || w > 16384 || h < 200 || h > 16384 || hz < 20 || hz > 600) {
                return null;
            }
            return new OutputMode(w, h, hz);
        } catch (Exception ignored) {
            return null;
        }
    }

    public static String normalizeTargetMode(String raw) {
        if (raw == null) return null;
        String s = raw.trim();
        if (s.isEmpty()) return null;
        if (TARGET_MODE_AUTO.equalsIgnoreCase(s)) {
            return TARGET_MODE_AUTO;
        }
        OutputMode m = parseOutputMode(s);
        return (m != null) ? m.specKey() : null;
    }

    public static boolean isValidTargetMode(String targetMode) {
        return normalizeTargetMode(targetMode) != null;
    }

    public static boolean isValidFreq(String freq) {
        if (freq == null || freq.isEmpty()) return false;
        try {
            int hz = Integer.parseInt(freq.trim());
            return hz >= 20 && hz <= 600;
        } catch (Exception ignored) {
            return false;
        }
    }

    public static Map<String, List<Integer>> groupModesByResolution(List<OutputMode> modes) {
        Map<String, List<Integer>> grouped = new LinkedHashMap<>();
        if (modes == null) return grouped;
        List<OutputMode> sorted = new ArrayList<>(modes);
        sortOutputModes(sorted);
        for (OutputMode m : sorted) {
            String key = m.resKey();
            List<Integer> rates = grouped.get(key);
            if (rates == null) {
                rates = new ArrayList<>();
                grouped.put(key, rates);
            }
            if (!rates.contains(m.hz)) {
                rates.add(m.hz);
            }
        }
        for (List<Integer> rates : grouped.values()) {
            Collections.sort(rates, Collections.reverseOrder());
        }
        return grouped;
    }

    public static String formatTargetModeLabel(String targetMode) {
        String norm = normalizeTargetMode(targetMode);
        if (norm == null || TARGET_MODE_AUTO.equals(norm)) {
            return "自动最佳";
        }
        OutputMode m = parseOutputMode(norm);
        return (m != null) ? m.displayFullLabel() : norm;
    }

    public static boolean isValidMode(String mode) {
        return MODE_MIRROR.equals(mode)
                || MODE_EXTEND.equals(mode)
                || MODE_EXTERNAL_ONLY.equals(mode)
                || MODE_DISABLED.equals(mode);
    }

    public static boolean isValidPrimary(String primary) {
        return PRIMARY_INTERNAL.equals(primary) || PRIMARY_EXTERNAL.equals(primary);
    }

    public static int clampBrightness(int value) {
        return Math.max(EXT_BRIGHTNESS_MIN, Math.min(EXT_BRIGHTNESS_MAX, value));
    }

    public static String normalizeBackend(String backend) {
        if (backend != null
                && (BACKEND_DDC.equalsIgnoreCase(backend)
                || "ddcci".equalsIgnoreCase(backend)
                || "ddc_ci".equalsIgnoreCase(backend))) {
            return BACKEND_DDC;
        }
        return BACKEND_HWC;
    }

    public static int modeIndex(String mode) {
        for (int i = 0; i < MODES.length; i++) {
            if (MODES[i].equals(mode)) return i;
        }
        return 1; // default: extend
    }

    public static void writeCommand(Context ctx, String mode, String freq, String action) {
        writeCommand(ctx, mode, freq, null, null, null, action);
    }

    public static void writePrimaryCommand(Context ctx, String primary) {
        if (!isValidPrimary(primary)) return;
        writeCommand(ctx, null, null, null, primary, null, null);
    }

    public static void writeTargetModeCommand(Context ctx, String targetMode) {
        String norm = normalizeTargetMode(targetMode);
        if (norm == null) return;
        writeCommand(ctx, null, null, norm, null, null, null);
    }

    public static void writeCommand(
            Context ctx,
            String mode,
            String freq,
            String primary,
            Integer extBrightness,
            String action) {
        writeCommand(ctx, mode, freq, null, primary, extBrightness, action);
    }

    public static void writeCommand(
            Context ctx,
            String mode,
            String freq,
            String targetMode,
            String primary,
            Integer extBrightness,
            String action) {
        StringBuilder sb = new StringBuilder();
        sb.append("seq=").append(System.currentTimeMillis()).append('_').append(System.nanoTime() & 0xFFFF).append('\n');
        if (mode != null && isValidMode(mode)) {
            sb.append("mode=").append(mode).append('\n');
        }
        String normTm = (targetMode != null) ? normalizeTargetMode(targetMode) : null;
        if (normTm != null) {
            sb.append("target_mode=").append(normTm).append('\n');
            OutputMode parsed = parseOutputMode(normTm);
            if (parsed != null) {
                sb.append("freq=").append(parsed.hz).append('\n');
            }
        } else if (isValidFreq(freq)) {
            sb.append("freq=").append(freq.trim()).append('\n');
        }
        if (primary != null && isValidPrimary(primary)) {
            sb.append("primary=").append(primary).append('\n');
        }
        if (extBrightness != null) {
            sb.append("ext_brightness=").append(clampBrightness(extBrightness)).append('\n');
        }
        if (action != null && !action.isEmpty()) {
            sb.append("action=").append(action).append('\n');
        }
        atomicWrite(ctx, "cmd", sb.toString(), true);
    }

    /**
     * Ultra-low-latency (<1ms) brightness command stream for interactive sliders.
     * Atomically renames brightness_cmd.tmp -> brightness_cmd so sheng_extdisplay_helper's
     * FileObserver/inotify wakes immediately with zero SELinux AVCs and zero UI thread stalls.
     */
    public static void writeBrightnessFastAsync(
            Context ctx, String target, int value, boolean showOsd) {
        final Context appCtx = ctx.getApplicationContext();
        final int clamped = clampBrightness(value);
        final boolean isInternal = OSD_TARGET_INTERNAL.equals(target);
        sFastIoExecutor.execute(() -> {
            StringBuilder sb = new StringBuilder();
            if (isInternal) {
                sb.append("int_brightness=").append(clamped).append('\n');
            } else {
                sb.append("ext_brightness=").append(clamped).append('\n');
            }
            sb.append("show_osd=").append(showOsd ? "1" : "0").append('\n');
            atomicWrite(appCtx, "brightness_cmd", sb.toString(), false);
        });
    }

    /**
     * Ultra-low-latency (<5ms) desktop windowing toggle command written to files/desktop_cmd
     * and picked up immediately by sheng_extdisplay_helper's FileObserver/inotify watcher.
     */
    public static void writeDesktopWindowingFastAsync(Context ctx, boolean enabled, String source) {
        final Context appCtx = ctx.getApplicationContext();
        final String src = (source != null && !source.isEmpty()) ? source : "ui";
        sFastIoExecutor.execute(() -> {
            StringBuilder sb = new StringBuilder();
            sb.append("seq=").append(System.currentTimeMillis()).append('_')
                    .append(System.nanoTime() & 0xFFFF).append('\n');
            sb.append("enabled=").append(enabled ? "1" : "0").append('\n');
            sb.append("source=").append(src).append('\n');
            atomicWrite(appCtx, "desktop_cmd", sb.toString(), false);
        });
    }

    public static String desktopTileSubtitle(DisplayState st) {
        if (st == null || !st.desktopWindowing) {
            return "已关闭";
        }
        if (st.connected && DESKTOP_SOURCE_EXT_CONNECTED.equals(st.desktopSource)) {
            return "已开启 · 外接";
        }
        if (DESKTOP_SOURCE_EXT_UNPLUGGED_KEPT.equals(st.desktopSource)) {
            return "已开启 · 保持";
        }
        return "已开启";
    }

    public static String desktopCardDesc(DisplayState st) {
        if (st == null || !st.desktopWindowing) {
            return "默认全屏打开应用；连接外接显示器时自动开启，或随时手动切换";
        }
        if (st.connected && DESKTOP_SOURCE_EXT_CONNECTED.equals(st.desktopSource)) {
            return "已随外接显示器自动开启（拔出后保持当前窗口，关闭后恢复全屏）";
        }
        if (DESKTOP_SOURCE_EXT_UNPLUGGED_KEPT.equals(st.desktopSource)) {
            return "外接显示器拔出后保持自由窗口状态，关闭开关即可全部恢复全屏";
        }
        return "应用将以自由多窗口模式打开，关闭开关将立即恢复全屏";
    }

    private static void atomicWrite(Context ctx, String fileName, String content, boolean syncDisk) {
        File dir = ctx.getFilesDir();
        if (!dir.exists()) {
            dir.mkdirs();
        }
        File tmp = new File(dir, fileName + ".tmp");
        File dst = new File(dir, fileName);
        try (FileOutputStream fos = new FileOutputStream(tmp)) {
            fos.write(content.getBytes(StandardCharsets.UTF_8));
            if (syncDisk) {
                fos.getFD().sync();
            }
        } catch (Exception ignored) {
            return;
        }
        tmp.setReadable(true, false);
        tmp.renameTo(dst);
    }

    public static String formatRes(String res) {
        if (res == null || res.isEmpty()) return "";
        return res.replace('x', '×').replace('X', '×');
    }

    public static String monitorDisplayName(DisplayState st) {
        return (st.name != null && !st.name.isEmpty()) ? st.name : "外接显示器";
    }

    public static String monitorHz(DisplayState st) {
        if (st == null) return "";
        if (st.hz != null && !st.hz.isEmpty()) return st.hz;
        return (st.freq != null) ? st.freq : "";
    }

    public static String formatActiveResHz(DisplayState st) {
        if (st == null) return "";
        String r = formatRes(st.res);
        String h = monitorHz(st);
        if (!r.isEmpty() && !h.isEmpty()) {
            return r + "@" + h + "Hz";
        }
        if (!r.isEmpty()) return r;
        if (!h.isEmpty()) return h + "Hz";
        return "";
    }

    public static String backendBadgeLabel(String backend) {
        return BACKEND_DDC.equals(normalizeBackend(backend)) ? "DDC/CI 硬件背光" : "屏幕调光";
    }

    public static String backendShortLabel(String backend) {
        return BACKEND_DDC.equals(normalizeBackend(backend)) ? "DDC/CI" : "屏幕调光";
    }

    public static String primaryShortLabel(DisplayState st) {
        return PRIMARY_EXTERNAL.equals(st.primary) ? "外接屏" : "内置屏幕";
    }

    public static boolean isExternalPrimaryEffective(DisplayState st) {
        return st != null
                && st.connected
                && MODE_EXTEND.equals(st.mode)
                && PRIMARY_EXTERNAL.equals(st.primary);
    }

    public static String formatMonitorSpec(DisplayState st) {
        if (!st.connected) {
            return "未检测到外接显示器";
        }
        String nm = monitorDisplayName(st);
        if (MODE_DISABLED.equals(st.mode)) {
            return nm + " · 视频输出已关闭";
        }
        String spec = formatActiveResHz(st);
        String base = spec.isEmpty() ? nm : (nm + " · " + spec);
        if (isExternalPrimaryEffective(st)) {
            return base + " · 主屏：外接";
        }
        return base;
    }

    public static String formatSettingsSummary(DisplayState st) {
        if (!st.connected) {
            return "未连接 · 支持镜像 / 拓展 / 仅外接（Win+P）";
        }
        String nm = monitorDisplayName(st);
        if (MODE_DISABLED.equals(st.mode)) {
            return "不使用 · " + nm + "（视频已关闭）";
        }
        String modeStr = modeLabel(st.mode);
        if (isExternalPrimaryEffective(st)) {
            modeStr += "（外接为主屏）";
        }
        String spec = formatActiveResHz(st);
        return spec.isEmpty()
                ? (modeStr + " · " + nm)
                : (modeStr + " · " + nm + " · " + spec);
    }

    public static String modeLabel(String mode) {
        if (MODE_MIRROR.equals(mode)) return "镜像";
        if (MODE_EXTEND.equals(mode)) return "拓展";
        if (MODE_EXTERNAL_ONLY.equals(mode)) return "仅外接";
        if (MODE_DISABLED.equals(mode)) return "不使用";
        return "拓展";
    }

    public static String modeDesc(String mode) {
        if (MODE_MIRROR.equals(mode)) return "平板与外接屏同步显示相同画面";
        if (MODE_EXTEND.equals(mode)) return "外接屏作为独立桌面，支持多窗口与键鼠跨屏";
        if (MODE_EXTERNAL_ONLY.equals(mode)) return "关闭平板屏幕，仅外接屏显示（拔线自动恢复）";
        if (MODE_DISABLED.equals(mode)) return "关闭外接视频输出，保留拓展坞外设与供电";
        return "";
    }

    public static final class BrightnessThrottle {
        private static final long INTERVAL_MS = 16L;
        private final Handler mHandler = new Handler(Looper.getMainLooper());
        private final Context mAppCtx;
        private long mLastSentMs = 0L;
        private int mLastSentValue = -1;
        private int mPendingValue = -1;
        private String mPendingTarget = OSD_TARGET_EXTERNAL;
        private boolean mHasPending = false;

        private final Runnable mFlushRunnable = () -> {
            if (!mHasPending) return;
            mHasPending = false;
            sendNow(mPendingTarget, mPendingValue);
        };

        public BrightnessThrottle(Context ctx) {
            mAppCtx = ctx.getApplicationContext();
        }

        public void stream(String target, int value, boolean flushImmediate) {
            int clamped = clampBrightness(value);
            mPendingTarget = target;
            mPendingValue = clamped;
            if (flushImmediate) {
                mHandler.removeCallbacks(mFlushRunnable);
                mHasPending = false;
                sendNow(target, clamped);
                return;
            }
            long now = SystemClock.uptimeMillis();
            long elapsed = now - mLastSentMs;
            if (elapsed >= INTERVAL_MS) {
                mHandler.removeCallbacks(mFlushRunnable);
                mHasPending = false;
                if (clamped != mLastSentValue) {
                    sendNow(target, clamped);
                }
            } else if (!mHasPending) {
                mHasPending = true;
                mHandler.postDelayed(mFlushRunnable, INTERVAL_MS - elapsed);
            }
        }

        public void reset() {
            mHandler.removeCallbacks(mFlushRunnable);
            mHasPending = false;
            mLastSentValue = -1;
        }

        private void sendNow(String target, int value) {
            mLastSentMs = SystemClock.uptimeMillis();
            mLastSentValue = value;
            writeBrightnessFastAsync(mAppCtx, target, value, false);
        }
    }

    public static String shortModeDesc(String mode) {
        if (MODE_MIRROR.equals(mode)) return "同步显示相同画面";
        if (MODE_EXTEND.equals(mode)) return "独立拓展桌面，键鼠自由跨屏";
        if (MODE_EXTERNAL_ONLY.equals(mode)) return "关闭平板屏，仅外接屏显示";
        if (MODE_DISABLED.equals(mode)) return "关闭外接视频，保留拓展坞外设";
        return "";
    }
}
