package com.xiaomi.sheng.sysctrl;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileReader;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.TimeUnit;

/** Process execution, hex/SSID codec, and /data/misc/bluedroid/bt_config.conf helpers. */
public final class ShellHelper {
    public static final String BT_CONFIG_PATH = "/data/misc/bluedroid/bt_config.conf";

    public static final class CmdResult {
        public final int exitCode;
        public final String stdout;
        public final String stderr;

        public CmdResult(int exitCode, String stdout, String stderr) {
            this.exitCode = exitCode;
            this.stdout = stdout;
            this.stderr = stderr;
        }
    }

    public static final class BtConfigDevice {
        public String address = "";
        public String name = "";
        public int btClass = 0;
        public int devType = 0;
        public int appearance = 0;
        public int addrType = -1;
        public final List<String> uuids = new ArrayList<>();
    }

    public static final class BtConfigData {
        public String adapterAddress = "";
        public final Map<String, BtConfigDevice> devices = new HashMap<>();
    }

    private ShellHelper() {}

    public static CmdResult runCmd(long timeoutMs, String... argv) {
        try {
            ProcessBuilder pb = new ProcessBuilder(argv);
            Process p = pb.start();
            ByteArrayOutputStream outBuf = new ByteArrayOutputStream();
            ByteArrayOutputStream errBuf = new ByteArrayOutputStream();
            Thread tOut = new Thread(() -> drain(p.getInputStream(), outBuf), "cmd-out");
            Thread tErr = new Thread(() -> drain(p.getErrorStream(), errBuf), "cmd-err");
            tOut.start();
            tErr.start();
            boolean finished = p.waitFor(timeoutMs, TimeUnit.MILLISECONDS);
            if (!finished) {
                p.destroyForcibly();
                tOut.join(500);
                tErr.join(500);
                return new CmdResult(-1,
                        outBuf.toString(StandardCharsets.UTF_8),
                        "timeout after " + timeoutMs + "ms: " + errBuf.toString(StandardCharsets.UTF_8));
            }
            tOut.join(1000);
            tErr.join(1000);
            return new CmdResult(p.exitValue(),
                    outBuf.toString(StandardCharsets.UTF_8),
                    errBuf.toString(StandardCharsets.UTF_8));
        } catch (Throwable t) {
            return new CmdResult(-1, "", t.getClass().getSimpleName() + ": " + t.getMessage());
        }
    }

    private static void drain(InputStream in, ByteArrayOutputStream out) {
        byte[] buf = new byte[4096];
        try {
            int n;
            while ((n = in.read(buf)) >= 0) {
                if (n > 0) {
                    out.write(buf, 0, n);
                }
            }
        } catch (IOException ignored) {
        }
    }

    public static String hexEncode(byte[] bytes) {
        if (bytes == null || bytes.length == 0) {
            return "";
        }
        StringBuilder sb = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) {
            int v = b & 0xff;
            if (v < 16) {
                sb.append('0');
            }
            sb.append(Integer.toHexString(v));
        }
        return sb.toString();
    }

    public static byte[] hexDecode(String hex) {
        if (hex == null || (hex.length() & 1) != 0) {
            return null;
        }
        int len = hex.length();
        byte[] out = new byte[len / 2];
        for (int i = 0; i < len; i += 2) {
            int hi = Character.digit(hex.charAt(i), 16);
            int lo = Character.digit(hex.charAt(i + 1), 16);
            if (hi < 0 || lo < 0) {
                return null;
            }
            out[i / 2] = (byte) ((hi << 4) | lo);
        }
        return out;
    }

    public static boolean isValidHex(String s) {
        if (s == null || s.isEmpty() || (s.length() & 1) != 0) {
            return false;
        }
        for (int i = 0; i < s.length(); i++) {
            if (Character.digit(s.charAt(i), 16) < 0) {
                return false;
            }
        }
        return true;
    }

    /** Decode WifiConfiguration/WifiInfo SSID string into raw UTF-8/SSID bytes. */
    public static byte[] decodeAndroidSsidBytes(String raw) {
        if (raw == null || raw.isEmpty() || "<unknown ssid>".equals(raw)) {
            return new byte[0];
        }
        if (raw.length() >= 2 && raw.charAt(0) == '"' && raw.charAt(raw.length() - 1) == '"') {
            return raw.substring(1, raw.length() - 1).getBytes(StandardCharsets.UTF_8);
        }
        if (isValidHex(raw)) {
            byte[] decoded = hexDecode(raw);
            if (decoded != null) {
                return decoded;
            }
        }
        return raw.getBytes(StandardCharsets.UTF_8);
    }

    public static String bytesToSsidString(byte[] bytes) {
        if (bytes == null || bytes.length == 0) {
            return "";
        }
        return new String(bytes, StandardCharsets.UTF_8);
    }

    public static String readSmallFile(String path) {
        File f = new File(path);
        if (!f.exists() || !f.canRead()) {
            return "";
        }
        StringBuilder sb = new StringBuilder();
        try (BufferedReader br = new BufferedReader(new FileReader(f, StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (sb.length() > 0) {
                    sb.append('\n');
                }
                sb.append(line);
            }
        } catch (IOException ignored) {
        }
        return sb.toString();
    }

    public static long readLongFile(String path, long fallback) {
        String s = readSmallFile(path).trim();
        if (s.isEmpty()) {
            return fallback;
        }
        try {
            return Long.parseLong(s);
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    public static BtConfigData parseBtConfig() {
        BtConfigData data = new BtConfigData();
        File f = new File(BT_CONFIG_PATH);
        if (!f.exists() || !f.canRead()) {
            return data;
        }
        String currentSection = "";
        BtConfigDevice currentDev = null;
        try (BufferedReader br = new BufferedReader(new FileReader(f, StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                String t = line.trim();
                if (t.isEmpty() || t.startsWith("#")) {
                    continue;
                }
                if (t.startsWith("[") && t.endsWith("]")) {
                    currentSection = t.substring(1, t.length() - 1).trim();
                    if (isMac(currentSection)) {
                        String mac = currentSection.toUpperCase(Locale.ROOT);
                        currentDev = data.devices.get(mac);
                        if (currentDev == null) {
                            currentDev = new BtConfigDevice();
                            currentDev.address = mac;
                            data.devices.put(mac, currentDev);
                        }
                    } else {
                        currentDev = null;
                    }
                    continue;
                }
                int eq = t.indexOf('=');
                if (eq <= 0) {
                    continue;
                }
                String k = t.substring(0, eq).trim();
                String v = t.substring(eq + 1).trim();
                if ("Adapter".equals(currentSection)) {
                    if ("Address".equals(k) && isMac(v)) {
                        data.adapterAddress = v.toUpperCase(Locale.ROOT);
                    }
                    continue;
                }
                if (currentDev == null) {
                    continue;
                }
                // Only inspect non-secret metadata fields; ignore LinkKey / LE_KEY_* entirely.
                switch (k) {
                    case "Name":
                        currentDev.name = v;
                        break;
                    case "DevClass":
                        currentDev.btClass = parseIntSafe(v, 0);
                        break;
                    case "DevType":
                        currentDev.devType = parseIntSafe(v, 0);
                        break;
                    case "Appearance":
                        currentDev.appearance = parseIntSafe(v, 0);
                        break;
                    case "AddrType":
                        currentDev.addrType = parseIntSafe(v, -1);
                        break;
                    case "Service":
                    case "ServiceLe":
                        for (String part : v.split("\\s+")) {
                            String u = part.trim().toLowerCase(Locale.ROOT);
                            if (!u.isEmpty() && !currentDev.uuids.contains(u)) {
                                currentDev.uuids.add(u);
                            }
                        }
                        break;
                    default:
                        break;
                }
            }
        } catch (IOException ignored) {
        }
        return data;
    }

    public static boolean isMac(String s) {
        if (s == null || s.length() != 17) {
            return false;
        }
        for (int i = 0; i < 17; i++) {
            char c = s.charAt(i);
            if (i % 3 == 2) {
                if (c != ':') {
                    return false;
                }
            } else if (Character.digit(c, 16) < 0) {
                return false;
            }
        }
        return true;
    }

    public static int parseIntSafe(String s, int fallback) {
        try {
            return Integer.parseInt(s.trim());
        } catch (NumberFormatException e) {
            return fallback;
        }
    }

    public static List<String> emptyStringList() {
        return Collections.emptyList();
    }
}
