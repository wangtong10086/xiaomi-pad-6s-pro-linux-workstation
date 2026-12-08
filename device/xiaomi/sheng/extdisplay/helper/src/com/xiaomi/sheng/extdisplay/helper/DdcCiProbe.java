package com.xiaomi.sheng.extdisplay.helper;

import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.TimeUnit;

/**
 * Hardware DDC/CI over DP AUX (I2C address 0x37, VCP 0x10 Luminance) probe and controller.
 *
 * Automatically detects whether a DP AUX I2C adapter exists in sysfs and whether a userspace
 * /dev/i2c-<N> chardev is available and responsive to DDC/CI VCP 0x10. On Xiaomi Pad 6S Pro
 * (sheng, GKI 5.15.167), i2c-6 (sde_dp_aux) is present in sysfs while CONFIG_I2C_CHARDEV and
 * CONFIG_DRM_DP_AUX_CHARDEV are disabled and msm_drm.ko's sde_dp_aux rejects non-EDID I2C
 * addresses, so this probe reports unavailable cleanly and lets the caller fall back to the
 * hardware-composited SurfaceControl dim layer.
 */
public final class DdcCiProbe {
    private static final String TAG = "ShengExtDdcCi";
    private static final int DDC_ADDR = 0x37;
    private static final int DDC_HOST_ADDR = 0x51;
    private static final int VCP_LUMINANCE = 0x10;

    private int mBusNumber = -1;
    private String mAdapterName = "";
    private boolean mDevNodePresent = false;
    private boolean mAvailable = false;
    private int mMaxValue = 100;
    private int mLastReadPercent = -1;
    private String mProbeReason = "not_probed";

    public synchronized boolean probe() {
        mBusNumber = -1;
        mAdapterName = "";
        mDevNodePresent = false;
        mAvailable = false;
        mMaxValue = 100;
        mLastReadPercent = -1;

        File sysI2c = new File("/sys/bus/i2c/devices");
        File[] entries = sysI2c.listFiles();
        if (entries == null) {
            mProbeReason = "/sys/bus/i2c/devices unreadable; fallback=hwc";
            return false;
        }

        for (File entry : entries) {
            String dirName = entry.getName();
            if (!dirName.startsWith("i2c-")) {
                continue;
            }
            Path namePath = Paths.get(entry.getAbsolutePath(), "name");
            String name = readTrimmed(namePath);
            if (name == null) {
                continue;
            }
            String lower = name.toLowerCase(Locale.ROOT);
            if (lower.contains("dp_aux") || lower.contains("dp-aux") || lower.contains("aux")) {
                try {
                    mBusNumber = Integer.parseInt(dirName.substring(4));
                    mAdapterName = name;
                    break;
                } catch (NumberFormatException ignored) {
                }
            }
        }

        if (mBusNumber < 0) {
            mProbeReason = "no DP AUX i2c adapter found in /sys/bus/i2c/devices; fallback=hwc";
            return false;
        }

        File devNode = new File("/dev/i2c-" + mBusNumber);
        mDevNodePresent = devNode.exists();
        if (!mDevNodePresent) {
            mProbeReason = "i2c-" + mBusNumber + "(" + mAdapterName
                    + ") present in sysfs; /dev/i2c-" + mBusNumber
                    + " absent (CONFIG_I2C_CHARDEV=n, CONFIG_DRM_DP_AUX_CHARDEV=n); fallback=hwc";
            Log.i(TAG, "DDC/CI probe: " + mProbeReason);
            return false;
        }

        if (!new File("/system/bin/i2ctransfer").canExecute()) {
            mProbeReason = "/dev/i2c-" + mBusNumber + " present but /system/bin/i2ctransfer missing; fallback=hwc";
            Log.w(TAG, "DDC/CI probe: " + mProbeReason);
            return false;
        }

        int[] vcp = readVcpLuminanceLocked();
        if (vcp == null) {
            mProbeReason = "/dev/i2c-" + mBusNumber + "(" + mAdapterName
                    + ") did not respond to DDC/CI 0x37 VCP 0x10; fallback=hwc";
            Log.i(TAG, "DDC/CI probe: " + mProbeReason);
            return false;
        }

        mMaxValue = Math.max(1, vcp[1]);
        mLastReadPercent = clampPercent((int) Math.round((vcp[0] * 100.0) / mMaxValue));
        mAvailable = true;
        mProbeReason = "DDC/CI active on /dev/i2c-" + mBusNumber + "(" + mAdapterName
                + "), VCP 0x10=" + vcp[0] + "/" + mMaxValue;
        Log.i(TAG, "DDC/CI probe OK: " + mProbeReason);
        return true;
    }

    public synchronized boolean isAvailable() {
        return mAvailable;
    }

    public synchronized String getBackendName() {
        return mAvailable ? "ddc" : "hwc";
    }

    public synchronized String getProbeReason() {
        return mProbeReason;
    }

    public synchronized int getBusNumber() {
        return mBusNumber;
    }

    public synchronized String getAdapterName() {
        return mAdapterName;
    }

    public synchronized boolean isDevNodePresent() {
        return mDevNodePresent;
    }

    public synchronized int getLastReadPercent() {
        return mLastReadPercent;
    }

    public synchronized boolean setBrightnessPercent(int percent) {
        if (!mAvailable || mBusNumber < 0) {
            return false;
        }
        int clamped = clampPercent(percent);
        int raw = (int) Math.round((clamped / 100.0) * mMaxValue);
        raw = Math.max(0, Math.min(mMaxValue, raw));
        int hi = (raw >> 8) & 0xFF;
        int lo = raw & 0xFF;

        // DDC/CI Set VCP Feature (0x03): dest=0x6E(0x37<<1), src=0x51, len=0x84, op=0x03, vcp=0x10, hi, lo, chk
        int chk = (DDC_ADDR << 1) ^ DDC_HOST_ADDR ^ 0x84 ^ 0x03 ^ VCP_LUMINANCE ^ hi ^ lo;
        String res = exec(1000L, "/system/bin/i2ctransfer", "-f", "-y",
                String.valueOf(mBusNumber),
                "w7@0x37",
                hex(DDC_HOST_ADDR), "0x84", "0x03", hex(VCP_LUMINANCE), hex(hi), hex(lo), hex(chk));
        if (res == null) {
            Log.w(TAG, "DDC/CI setBrightness failed on i2c-" + mBusNumber + "; falling back to HWC");
            mAvailable = false;
            mProbeReason = "DDC/CI write failed on i2c-" + mBusNumber + "; fallback=hwc";
            return false;
        }
        mLastReadPercent = clamped;
        return true;
    }

    private int[] readVcpLuminanceLocked() {
        // DDC/CI Get VCP Feature (0x01): src=0x51, len=0x82, op=0x01, vcp=0x10, chk
        int chk = (DDC_ADDR << 1) ^ DDC_HOST_ADDR ^ 0x82 ^ 0x01 ^ VCP_LUMINANCE;
        String wRes = exec(1000L, "/system/bin/i2ctransfer", "-f", "-y",
                String.valueOf(mBusNumber),
                "w5@0x37",
                hex(DDC_HOST_ADDR), "0x82", "0x01", hex(VCP_LUMINANCE), hex(chk));
        if (wRes == null) {
            return null;
        }
        try {
            Thread.sleep(50L);
        } catch (InterruptedException ignored) {
            Thread.currentThread().interrupt();
        }
        String rRes = exec(1000L, "/system/bin/i2ctransfer", "-f", "-y",
                String.valueOf(mBusNumber),
                "r12@0x37");
        if (rRes == null || rRes.isEmpty()) {
            return null;
        }
        List<Integer> bytes = parseHexBytes(rRes);
        if (bytes.size() < 11) {
            return null;
        }
        // Standard VCP Feature Reply: [0]=0x6e [1]=0x88 [2]=0x02 [3]=rc(0) [4]=vcp [5]=type [6]=mh [7]=ml [8]=sh [9]=sl [10]=chk
        if (bytes.get(2) != 0x02 || bytes.get(3) != 0x00 || bytes.get(4) != VCP_LUMINANCE) {
            return null;
        }
        int expectedChk = 0x50; // host read address (0x6f ^ 0x6e -> 0x50 virtual xor per DDC/CI spec)
        for (int i = 0; i < 10; i++) {
            expectedChk ^= bytes.get(i);
        }
        if ((expectedChk & 0xFF) != (bytes.get(10) & 0xFF)) {
            Log.w(TAG, "DDC/CI reply checksum mismatch: got=" + bytes.get(10) + " exp=" + (expectedChk & 0xFF));
            return null;
        }
        int maxVal = ((bytes.get(6) & 0xFF) << 8) | (bytes.get(7) & 0xFF);
        int curVal = ((bytes.get(8) & 0xFF) << 8) | (bytes.get(9) & 0xFF);
        if (maxVal <= 0 || curVal > maxVal) {
            return null;
        }
        return new int[]{curVal, maxVal};
    }

    private static List<Integer> parseHexBytes(String out) {
        List<Integer> list = new ArrayList<>();
        for (String tok : out.trim().split("\\s+")) {
            if (tok.startsWith("0x") || tok.startsWith("0X")) {
                try {
                    list.add(Integer.parseInt(tok.substring(2), 16));
                } catch (NumberFormatException ignored) {
                }
            }
        }
        return list;
    }

    private static String hex(int v) {
        return String.format(Locale.ROOT, "0x%02x", v & 0xFF);
    }

    private static int clampPercent(int pct) {
        return Math.max(10, Math.min(100, pct));
    }

    private static String readTrimmed(Path p) {
        try {
            return Files.readString(p, StandardCharsets.UTF_8).trim();
        } catch (Exception e) {
            return null;
        }
    }

    private static String exec(long timeoutMs, String... cmd) {
        Process p = null;
        try {
            p = new ProcessBuilder(cmd).redirectErrorStream(true).start();
            StringBuilder sb = new StringBuilder();
            try (BufferedReader br = new BufferedReader(
                    new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = br.readLine()) != null) {
                    if (sb.length() > 0) sb.append('\n');
                    sb.append(line);
                }
            }
            if (!p.waitFor(timeoutMs, TimeUnit.MILLISECONDS)) {
                p.destroyForcibly();
                return null;
            }
            return p.exitValue() == 0 ? sb.toString() : null;
        } catch (Exception e) {
            if (p != null) {
                p.destroyForcibly();
            }
            return null;
        }
    }
}
