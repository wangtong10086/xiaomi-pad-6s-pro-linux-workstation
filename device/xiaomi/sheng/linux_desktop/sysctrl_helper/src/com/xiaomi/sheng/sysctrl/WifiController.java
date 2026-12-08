package com.xiaomi.sheng.sysctrl;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.RouteInfo;
import android.net.wifi.ScanResult;
import android.net.wifi.SupplicantState;
import android.net.wifi.WifiConfiguration;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.net.wifi.WifiSsid;
import java.net.Inet4Address;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/** Controls Android Wi-Fi and queries ConnectivityManager / WifiManager state. */
public final class WifiController {
    private static final Pattern SCAN_LINE_RE = Pattern.compile(
            "^\\s*([0-9a-fA-F:]{17})\\s+(\\d+)\\s+(-?\\d+)\\S*\\s+\\S+\\s+(.*)$");

    private final Context context;
    private final WifiManager wifiManager;
    private final ConnectivityManager connectivityManager;
    private final Runnable onChanged;
    private volatile String lastSignature = "";
    private volatile boolean registered = false;

    public WifiController(Context ctx, Executor callbackExecutor, Runnable onChanged) {
        this.context = ctx;
        this.wifiManager = ctx.getSystemService(WifiManager.class);
        this.connectivityManager = ctx.getSystemService(ConnectivityManager.class);
        this.onChanged = onChanged;
        registerCallbacks(callbackExecutor);
    }

    private void registerCallbacks(Executor executor) {
        if (registered) {
            return;
        }
        registered = true;
        try {
            IntentFilter filter = new IntentFilter();
            filter.addAction(WifiManager.WIFI_STATE_CHANGED_ACTION);
            filter.addAction(WifiManager.NETWORK_STATE_CHANGED_ACTION);
            filter.addAction(WifiManager.SCAN_RESULTS_AVAILABLE_ACTION);
            context.registerReceiver(new BroadcastReceiver() {
                @Override
                public void onReceive(Context c, Intent intent) {
                    notifyChanged();
                }
            }, filter, Context.RECEIVER_EXPORTED);
        } catch (Throwable ignored) {
        }
        if (wifiManager != null) {
            try {
                wifiManager.registerScanResultsCallback(executor, new WifiManager.ScanResultsCallback() {
                    @Override
                    public void onScanResultsAvailable() {
                        notifyChanged();
                    }
                });
            } catch (Throwable ignored) {
            }
        }
        if (connectivityManager != null) {
            try {
                NetworkRequest req = new NetworkRequest.Builder()
                        .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                        .build();
                connectivityManager.registerNetworkCallback(req, new ConnectivityManager.NetworkCallback() {
                    @Override
                    public void onAvailable(Network network) {
                        notifyChanged();
                    }

                    @Override
                    public void onLost(Network network) {
                        notifyChanged();
                    }

                    @Override
                    public void onCapabilitiesChanged(Network network, NetworkCapabilities nc) {
                        notifyChanged();
                    }

                    @Override
                    public void onLinkPropertiesChanged(Network network, LinkProperties lp) {
                        notifyChanged();
                    }
                });
            } catch (Throwable ignored) {
            }
        }
    }

    private void notifyChanged() {
        if (onChanged != null) {
            onChanged.run();
        }
    }

    public boolean pollCheckChanged() {
        String sig = computeQuickSignature();
        if (!sig.equals(lastSignature)) {
            lastSignature = sig;
            return true;
        }
        return false;
    }

    private String computeQuickSignature() {
        if (wifiManager == null) {
            return "no_wm";
        }
        try {
            boolean enabled = wifiManager.isWifiEnabled();
            int state = wifiManager.getWifiState();
            WifiInfo wi = wifiManager.getConnectionInfo();
            String bssid = wi != null && wi.getBSSID() != null ? wi.getBSSID() : "";
            String sup = wi != null && wi.getSupplicantState() != null ? wi.getSupplicantState().name() : "";
            int netId = wi != null ? wi.getNetworkId() : -1;
            int scanCnt = 0;
            try {
                List<ScanResult> sr = wifiManager.getScanResults();
                if (sr != null) {
                    scanCnt = sr.size();
                }
            } catch (Throwable ignored) {
            }
            int savedCnt = 0;
            try {
                List<WifiConfiguration> cfg = wifiManager.getConfiguredNetworks();
                if (cfg != null) {
                    savedCnt = cfg.size();
                }
            } catch (Throwable ignored) {
            }
            return enabled + "|" + state + "|" + bssid + "|" + sup + "|" + netId + "|" + scanCnt + "|" + savedCnt;
        } catch (Throwable t) {
            return "err:" + t.getMessage();
        }
    }

    public JSONObject getStatusJson() throws JSONException {
        JSONObject res = new JSONObject();
        if (wifiManager == null) {
            res.put("enabled", false);
            res.put("state", WifiManager.WIFI_STATE_UNKNOWN);
            res.put("connected", false);
            res.put("savedNetworks", new JSONArray());
            res.put("scanResults", new JSONArray());
            return res;
        }

        boolean enabled = wifiManager.isWifiEnabled();
        int state = wifiManager.getWifiState();
        WifiInfo wi = null;
        try {
            wi = wifiManager.getConnectionInfo();
        } catch (Throwable ignored) {
        }

        Network wifiNet = findWifiNetwork();
        LinkProperties lp = (wifiNet != null && connectivityManager != null)
                ? connectivityManager.getLinkProperties(wifiNet) : null;
        NetworkCapabilities nc = (wifiNet != null && connectivityManager != null)
                ? connectivityManager.getNetworkCapabilities(wifiNet) : null;

        String iface = (lp != null && lp.getInterfaceName() != null && !lp.getInterfaceName().isEmpty())
                ? lp.getInterfaceName() : "wlan0";
        String mac = ShellHelper.readSmallFile("/sys/class/net/" + iface + "/address").trim().toUpperCase(Locale.ROOT);
        if (mac.isEmpty() && wi != null && wi.getMacAddress() != null) {
            mac = wi.getMacAddress().toUpperCase(Locale.ROOT);
        }

        byte[] activeSsidBytes = extractWifiInfoSsidBytes(wi);
        String activeSsid = ShellHelper.bytesToSsidString(activeSsidBytes);
        String activeSsidHex = ShellHelper.hexEncode(activeSsidBytes);
        String activeBssid = (wi != null && wi.getBSSID() != null && !"02:00:00:00:00:00".equals(wi.getBSSID()))
                ? wi.getBSSID().toUpperCase(Locale.ROOT) : "";
        boolean isCompleted = wi != null
                && wi.getSupplicantState() == SupplicantState.COMPLETED
                && (activeSsidBytes.length > 0 || wifiNet != null);

        res.put("enabled", enabled);
        res.put("state", state);
        res.put("iface", iface);
        res.put("mac", mac);
        res.put("connected", isCompleted);
        res.put("ssid", isCompleted ? activeSsid : "");
        res.put("ssidHex", isCompleted ? activeSsidHex : "");
        res.put("bssid", isCompleted ? activeBssid : "");
        res.put("rssi", wi != null ? wi.getRssi() : -127);
        res.put("freq", wi != null ? wi.getFrequency() : 0);
        res.put("linkSpeedMbps", wi != null ? wi.getLinkSpeed() : 0);
        res.put("netId", wi != null ? wi.getNetworkId() : -1);
        res.put("security", wi != null ? securityTypeToString(wi.getCurrentSecurityType()) : "open");

        String ipv4 = "";
        int prefixLen = 0;
        String gateway = "";
        JSONArray dns = new JSONArray();
        String ipv6 = "";
        int ipv6PrefixLen = 0;
        String ipv6Gateway = "";
        JSONArray dns6 = new JSONArray();

        if (lp != null) {
            for (LinkAddress la : lp.getLinkAddresses()) {
                InetAddress addr = la.getAddress();
                if (addr instanceof Inet4Address && ipv4.isEmpty()) {
                    ipv4 = addr.getHostAddress();
                    prefixLen = la.getPrefixLength();
                } else if (addr instanceof Inet6Address && !addr.isLinkLocalAddress() && ipv6.isEmpty()) {
                    ipv6 = addr.getHostAddress();
                    ipv6PrefixLen = la.getPrefixLength();
                }
            }
            for (RouteInfo r : lp.getRoutes()) {
                if (r.isDefaultRoute() && r.hasGateway()) {
                    InetAddress gw = r.getGateway();
                    if (gw instanceof Inet4Address && gateway.isEmpty()) {
                        gateway = gw.getHostAddress();
                    } else if (gw instanceof Inet6Address && ipv6Gateway.isEmpty()) {
                        ipv6Gateway = gw.getHostAddress();
                    }
                }
            }
            for (InetAddress d : lp.getDnsServers()) {
                if (d instanceof Inet4Address) {
                    dns.put(d.getHostAddress());
                } else if (d instanceof Inet6Address) {
                    dns6.put(d.getHostAddress());
                }
            }
        }
        res.put("ipv4", ipv4);
        res.put("prefixLen", prefixLen);
        res.put("gateway", gateway);
        res.put("dns", dns);
        res.put("ipv6", ipv6);
        res.put("ipv6PrefixLen", ipv6PrefixLen);
        res.put("ipv6Gateway", ipv6Gateway);
        res.put("dns6", dns6);
        res.put("validated", nc != null && nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED));
        res.put("portal", nc != null && nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_CAPTIVE_PORTAL));
        res.put("rxBytes", ShellHelper.readLongFile("/sys/class/net/" + iface + "/statistics/rx_bytes", 0L));
        res.put("txBytes", ShellHelper.readLongFile("/sys/class/net/" + iface + "/statistics/tx_bytes", 0L));

        res.put("savedNetworks", buildSavedNetworks());
        res.put("scanResults", buildScanResults());
        lastSignature = computeQuickSignature();
        return res;
    }

    private Network findWifiNetwork() {
        if (connectivityManager == null) {
            return null;
        }
        Network active = connectivityManager.getActiveNetwork();
        if (active != null) {
            NetworkCapabilities nc = connectivityManager.getNetworkCapabilities(active);
            if (nc != null && nc.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                return active;
            }
        }
        for (Network net : connectivityManager.getAllNetworks()) {
            NetworkCapabilities nc = connectivityManager.getNetworkCapabilities(net);
            if (nc != null && nc.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                return net;
            }
        }
        return null;
    }

    private byte[] extractWifiInfoSsidBytes(WifiInfo wi) {
        if (wi == null) {
            return new byte[0];
        }
        try {
            Object wssid = wi.getClass().getMethod("getWifiSsid").invoke(wi);
            if (wssid instanceof WifiSsid) {
                byte[] b = ((WifiSsid) wssid).getBytes();
                if (b != null && b.length > 0) {
                    return b;
                }
            }
        } catch (Throwable ignored) {
        }
        return ShellHelper.decodeAndroidSsidBytes(wi.getSSID());
    }

    private JSONArray buildSavedNetworks() throws JSONException {
        Map<Integer, JSONObject> byId = new LinkedHashMap<>();
        List<WifiConfiguration> configs = null;
        try {
            configs = wifiManager.getPrivilegedConfiguredNetworks();
        } catch (Throwable ignored) {
        }
        if (configs == null || configs.isEmpty()) {
            try {
                configs = wifiManager.getConfiguredNetworks();
            } catch (Throwable ignored) {
            }
        }
        if (configs != null) {
            for (WifiConfiguration cfg : configs) {
                if (cfg.networkId < 0) {
                    continue;
                }
                byte[] ssidBytes = ShellHelper.decodeAndroidSsidBytes(cfg.SSID);
                if (ssidBytes.length == 0) {
                    continue;
                }
                String sec = securityFromConfig(cfg);
                JSONObject existing = byId.get(cfg.networkId);
                if (existing != null) {
                    String prevSec = existing.optString("security", "open");
                    if ("wpa2".equals(prevSec) && "wpa3".equals(sec)) {
                        existing.put("security", "wpa2/wpa3");
                    }
                    continue;
                }
                JSONObject o = new JSONObject();
                o.put("netId", cfg.networkId);
                o.put("ssid", ShellHelper.bytesToSsidString(ssidBytes));
                o.put("ssidHex", ShellHelper.hexEncode(ssidBytes));
                o.put("security", sec);
                o.put("hidden", cfg.hiddenSSID);
                byId.put(cfg.networkId, o);
            }
        }
        JSONArray arr = new JSONArray();
        for (JSONObject o : byId.values()) {
            arr.put(o);
        }
        return arr;
    }

    private JSONArray buildScanResults() throws JSONException {
        List<ScanResult> raw = null;
        try {
            raw = wifiManager.getScanResults();
        } catch (Throwable ignored) {
        }
        List<ScanRow> rows = new ArrayList<>();
        if (raw != null && !raw.isEmpty()) {
            for (ScanResult sr : raw) {
                byte[] ssidBytes = null;
                WifiSsid ws = sr.getWifiSsid();
                if (ws != null) {
                    ssidBytes = ws.getBytes();
                }
                if ((ssidBytes == null || ssidBytes.length == 0) && sr.SSID != null && !sr.SSID.isEmpty()) {
                    ssidBytes = sr.SSID.getBytes(StandardCharsets.UTF_8);
                }
                if (ssidBytes == null || ssidBytes.length == 0 || sr.BSSID == null) {
                    continue;
                }
                String flags = sr.capabilities != null ? sr.capabilities : "";
                int[] secTypes = sr.getSecurityTypes();
                String sec = securityFromScan(flags, secTypes);
                rows.add(new ScanRow(
                        ShellHelper.hexEncode(ssidBytes),
                        ShellHelper.bytesToSsidString(ssidBytes),
                        sr.BSSID.toUpperCase(Locale.ROOT),
                        sr.frequency,
                        sr.level,
                        flags,
                        sec));
            }
        } else if (wifiManager.isWifiEnabled()) {
            parseCmdWifiScanResults(rows);
        }

        // Deduplicate by BSSID keeping the strongest entry, then sort descending by RSSI.
        Map<String, ScanRow> bestByBssid = new HashMap<>();
        for (ScanRow row : rows) {
            ScanRow prev = bestByBssid.get(row.bssid);
            if (prev == null || row.rssi > prev.rssi) {
                bestByBssid.put(row.bssid, row);
            }
        }
        List<ScanRow> sorted = new ArrayList<>(bestByBssid.values());
        sorted.sort(Comparator.comparingInt((ScanRow r) -> r.rssi).reversed());

        JSONArray arr = new JSONArray();
        for (ScanRow r : sorted) {
            JSONObject o = new JSONObject();
            o.put("ssidHex", r.ssidHex);
            o.put("ssid", r.ssid);
            o.put("bssid", r.bssid);
            o.put("freq", r.freq);
            o.put("rssi", r.rssi);
            o.put("flags", r.flags);
            o.put("security", r.security);
            arr.put(o);
        }
        return arr;
    }

    private void parseCmdWifiScanResults(List<ScanRow> out) {
        ShellHelper.CmdResult cmd = ShellHelper.runCmd(4000, "cmd", "wifi", "list-scan-results");
        if (cmd.exitCode != 0 || cmd.stdout.isEmpty()) {
            return;
        }
        for (String line : cmd.stdout.split("\n")) {
            Matcher m = SCAN_LINE_RE.matcher(line);
            if (!m.matches()) {
                continue;
            }
            String bssid = m.group(1).toUpperCase(Locale.ROOT);
            int freq = ShellHelper.parseIntSafe(m.group(2), 0);
            int rssi = ShellHelper.parseIntSafe(m.group(3), -99);
            String rest = m.group(4).trim();
            int flagIdx = rest.indexOf('[');
            String ssid = (flagIdx >= 0 ? rest.substring(0, flagIdx) : rest).trim();
            String flags = flagIdx >= 0 ? rest.substring(flagIdx).trim() : "";
            if (ssid.isEmpty()) {
                continue;
            }
            byte[] bytes = ssid.getBytes(StandardCharsets.UTF_8);
            out.add(new ScanRow(ShellHelper.hexEncode(bytes), ssid, bssid, freq, rssi, flags,
                    securityFromScan(flags, null)));
        }
    }

    private static final class ScanRow {
        final String ssidHex;
        final String ssid;
        final String bssid;
        final int freq;
        final int rssi;
        final String flags;
        final String security;

        ScanRow(String ssidHex, String ssid, String bssid, int freq, int rssi, String flags, String security) {
            this.ssidHex = ssidHex;
            this.ssid = ssid;
            this.bssid = bssid;
            this.freq = freq;
            this.rssi = rssi;
            this.flags = flags;
            this.security = security;
        }
    }

    public JSONObject setEnabled(boolean enabled) throws JSONException {
        boolean ok = false;
        if (wifiManager != null) {
            try {
                ok = wifiManager.setWifiEnabled(enabled);
            } catch (Throwable ignored) {
            }
        }
        if (!ok) {
            ShellHelper.CmdResult res = ShellHelper.runCmd(
                    5000, "cmd", "wifi", "set-wifi-enabled", enabled ? "enabled" : "disabled");
            ok = (res.exitCode == 0);
        }
        notifyChanged();
        JSONObject out = new JSONObject();
        out.put("enabled", enabled);
        out.put("accepted", ok);
        return out;
    }

    public JSONObject startScan() throws JSONException {
        boolean ok = false;
        if (wifiManager != null) {
            try {
                ok = wifiManager.startScan();
            } catch (Throwable ignored) {
            }
        }
        if (!ok) {
            ShellHelper.CmdResult res = ShellHelper.runCmd(5000, "cmd", "wifi", "start-scan");
            ok = (res.exitCode == 0);
        }
        JSONObject out = new JSONObject();
        out.put("started", ok);
        return out;
    }

    public JSONObject connect(JSONObject params) throws JSONException {
        if (wifiManager == null) {
            throw new IllegalStateException("WifiManager unavailable");
        }
        String ssidHex = params.optString("ssidHex", "").trim();
        String ssid = params.optString("ssid", "");
        String security = params.optString("security", "").trim().toLowerCase(Locale.ROOT);
        String passphrase = params.optString("passphrase", "");
        int netId = params.optInt("netId", -1);

        if (ssidHex.isEmpty() && !ssid.isEmpty()) {
            ssidHex = ShellHelper.hexEncode(ssid.getBytes(StandardCharsets.UTF_8));
        }

        // If connecting to an existing saved network without a new passphrase:
        if (passphrase.isEmpty()) {
            if (netId < 0 && !ssidHex.isEmpty()) {
                netId = findSavedNetIdByHex(ssidHex);
            }
            if (netId >= 0) {
                boolean enabled = wifiManager.enableNetwork(netId, true);
                boolean reconnected = wifiManager.reconnect();
                boolean asyncOk = connectByNetIdSync(netId);
                notifyChanged();
                JSONObject out = new JSONObject();
                out.put("mode", "saved");
                out.put("netId", netId);
                out.put("ok", enabled || reconnected || asyncOk);
                return out;
            }
        }

        if (ssidHex.isEmpty() || !ShellHelper.isValidHex(ssidHex)) {
            throw new IllegalArgumentException("wifi_connect requires valid ssidHex/ssid or saved netId");
        }

        String secArg = normalizeCmdWifiSecurity(security, !passphrase.isEmpty());
        if (("wpa2".equals(secArg) || "wpa3".equals(secArg) || "wep".equals(secArg)) && passphrase.isEmpty()) {
            throw new IllegalArgumentException("Passphrase required for security=" + secArg);
        }

        // Prefer `cmd wifi connect-network <hexSsid> <sec> [passphrase] -x` unless passphrase starts with '-'
        if (!passphrase.startsWith("-")) {
            List<String> argv = new ArrayList<>();
            argv.add("cmd");
            argv.add("wifi");
            argv.add("connect-network");
            argv.add(ssidHex);
            argv.add(secArg);
            if ("wpa2".equals(secArg) || "wpa3".equals(secArg) || "wep".equals(secArg)) {
                argv.add(passphrase);
            }
            argv.add("-x");
            ShellHelper.CmdResult cmdRes = ShellHelper.runCmd(10000, argv.toArray(new String[0]));
            if (cmdRes.exitCode == 0 && !cmdRes.stdout.contains("Connection failed")) {
                notifyChanged();
                JSONObject out = new JSONObject();
                out.put("mode", "cmd_connect");
                out.put("security", secArg);
                out.put("output", cmdRes.stdout.trim());
                return out;
            }
        }

        // Direct WifiConfiguration fallback (handles leading '-' passphrases and direct framework connect).
        WifiConfiguration cfg = new WifiConfiguration();
        cfg.SSID = ssidHex;
        switch (secArg) {
            case "open":
                cfg.setSecurityParams(WifiConfiguration.SECURITY_TYPE_OPEN);
                break;
            case "owe":
                cfg.setSecurityParams(WifiConfiguration.SECURITY_TYPE_OWE);
                break;
            case "wpa3":
                cfg.setSecurityParams(WifiConfiguration.SECURITY_TYPE_SAE);
                cfg.preSharedKey = "\"" + passphrase + "\"";
                break;
            case "wep":
                cfg.setSecurityParams(WifiConfiguration.SECURITY_TYPE_WEP);
                if ((passphrase.length() == 10 || passphrase.length() == 26 || passphrase.length() == 58)
                        && passphrase.matches("[0-9A-Fa-f]*")) {
                    cfg.wepKeys[0] = passphrase;
                } else {
                    cfg.wepKeys[0] = "\"" + passphrase + "\"";
                }
                break;
            case "wpa2":
            default:
                cfg.setSecurityParams(WifiConfiguration.SECURITY_TYPE_PSK);
                cfg.preSharedKey = "\"" + passphrase + "\"";
                break;
        }
        boolean connected = connectByConfigSync(cfg);
        notifyChanged();
        if (!connected) {
            throw new IllegalStateException("WifiManager.connect failed");
        }
        JSONObject out = new JSONObject();
        out.put("mode", "api_connect");
        out.put("security", secArg);
        return out;
    }

    public JSONObject disconnect() throws JSONException {
        boolean ok = wifiManager != null && wifiManager.disconnect();
        notifyChanged();
        JSONObject out = new JSONObject();
        out.put("disconnected", ok);
        return out;
    }

    public JSONObject forget(JSONObject params) throws JSONException {
        if (wifiManager == null) {
            throw new IllegalStateException("WifiManager unavailable");
        }
        int netId = params.optInt("netId", -1);
        String ssidHex = params.optString("ssidHex", "").trim();
        String ssid = params.optString("ssid", "");
        if (netId < 0) {
            if (ssidHex.isEmpty() && !ssid.isEmpty()) {
                ssidHex = ShellHelper.hexEncode(ssid.getBytes(StandardCharsets.UTF_8));
            }
            if (!ssidHex.isEmpty()) {
                netId = findSavedNetIdByHex(ssidHex);
            }
        }
        if (netId < 0) {
            throw new IllegalArgumentException("Network not found to forget");
        }
        boolean ok = forgetSync(netId);
        if (!ok) {
            ShellHelper.CmdResult cmdRes = ShellHelper.runCmd(5000, "cmd", "wifi", "forget-network", String.valueOf(netId));
            ok = (cmdRes.exitCode == 0);
        }
        notifyChanged();
        JSONObject out = new JSONObject();
        out.put("netId", netId);
        out.put("forgot", ok);
        return out;
    }

    private int findSavedNetIdByHex(String targetHex) {
        List<WifiConfiguration> configs = null;
        try {
            configs = wifiManager.getPrivilegedConfiguredNetworks();
        } catch (Throwable ignored) {
        }
        if (configs == null || configs.isEmpty()) {
            try {
                configs = wifiManager.getConfiguredNetworks();
            } catch (Throwable ignored) {
            }
        }
        if (configs == null) {
            return -1;
        }
        for (WifiConfiguration cfg : configs) {
            String hex = ShellHelper.hexEncode(ShellHelper.decodeAndroidSsidBytes(cfg.SSID));
            if (targetHex.equalsIgnoreCase(hex)) {
                return cfg.networkId;
            }
        }
        return -1;
    }

    private boolean connectByNetIdSync(int netId) {
        CountDownLatch latch = new CountDownLatch(1);
        final boolean[] ok = new boolean[1];
        try {
            wifiManager.connect(netId, new WifiManager.ActionListener() {
                @Override
                public void onSuccess() {
                    ok[0] = true;
                    latch.countDown();
                }

                @Override
                public void onFailure(int reason) {
                    latch.countDown();
                }
            });
            latch.await(6, TimeUnit.SECONDS);
        } catch (Throwable ignored) {
        }
        return ok[0];
    }

    private boolean connectByConfigSync(WifiConfiguration cfg) {
        CountDownLatch latch = new CountDownLatch(1);
        final boolean[] ok = new boolean[1];
        try {
            wifiManager.connect(cfg, new WifiManager.ActionListener() {
                @Override
                public void onSuccess() {
                    ok[0] = true;
                    latch.countDown();
                }

                @Override
                public void onFailure(int reason) {
                    latch.countDown();
                }
            });
            latch.await(6, TimeUnit.SECONDS);
        } catch (Throwable ignored) {
        }
        return ok[0];
    }

    private boolean forgetSync(int netId) {
        CountDownLatch latch = new CountDownLatch(1);
        final boolean[] ok = new boolean[1];
        try {
            wifiManager.forget(netId, new WifiManager.ActionListener() {
                @Override
                public void onSuccess() {
                    ok[0] = true;
                    latch.countDown();
                }

                @Override
                public void onFailure(int reason) {
                    latch.countDown();
                }
            });
            latch.await(5, TimeUnit.SECONDS);
        } catch (Throwable ignored) {
        }
        return ok[0];
    }

    private static String normalizeCmdWifiSecurity(String sec, boolean hasPassphrase) {
        if (sec == null || sec.isEmpty()) {
            return hasPassphrase ? "wpa2" : "open";
        }
        if (sec.contains("sae") || sec.contains("wpa3")) {
            return sec.contains("wpa2") || sec.contains("psk") ? "wpa2" : "wpa3";
        }
        if (sec.contains("wpa") || sec.contains("psk")) {
            return "wpa2";
        }
        if (sec.contains("wep")) {
            return "wep";
        }
        if (sec.contains("owe")) {
            return "owe";
        }
        if (sec.contains("open") || sec.contains("none")) {
            return "open";
        }
        return hasPassphrase ? "wpa2" : "open";
    }

    private static String securityTypeToString(int t) {
        switch (t) {
            case WifiConfiguration.SECURITY_TYPE_OPEN:
                return "open";
            case WifiConfiguration.SECURITY_TYPE_WEP:
                return "wep";
            case WifiConfiguration.SECURITY_TYPE_PSK:
                return "wpa2";
            case WifiConfiguration.SECURITY_TYPE_SAE:
                return "wpa3";
            case WifiConfiguration.SECURITY_TYPE_OWE:
                return "owe";
            case WifiConfiguration.SECURITY_TYPE_EAP:
            case WifiConfiguration.SECURITY_TYPE_EAP_WPA3_ENTERPRISE:
            case WifiConfiguration.SECURITY_TYPE_EAP_WPA3_ENTERPRISE_192_BIT:
                return "eap";
            default:
                return "wpa2";
        }
    }

    private static String securityFromConfig(WifiConfiguration cfg) {
        try {
            java.lang.reflect.Method m = cfg.getClass().getMethod("isSecurityType", int.class);
            boolean hasPsk = Boolean.TRUE.equals(m.invoke(cfg, WifiConfiguration.SECURITY_TYPE_PSK));
            boolean hasSae = Boolean.TRUE.equals(m.invoke(cfg, WifiConfiguration.SECURITY_TYPE_SAE));
            if (hasPsk && hasSae) {
                return "wpa2/wpa3";
            }
            if (hasSae) {
                return "wpa3";
            }
            if (hasPsk) {
                return "wpa2";
            }
            if (Boolean.TRUE.equals(m.invoke(cfg, WifiConfiguration.SECURITY_TYPE_OWE))) {
                return "owe";
            }
            if (Boolean.TRUE.equals(m.invoke(cfg, WifiConfiguration.SECURITY_TYPE_WEP))) {
                return "wep";
            }
            if (Boolean.TRUE.equals(m.invoke(cfg, WifiConfiguration.SECURITY_TYPE_EAP))
                    || Boolean.TRUE.equals(m.invoke(cfg, WifiConfiguration.SECURITY_TYPE_EAP_WPA3_ENTERPRISE))
                    || Boolean.TRUE.equals(m.invoke(cfg, WifiConfiguration.SECURITY_TYPE_EAP_WPA3_ENTERPRISE_192_BIT))) {
                return "eap";
            }
            if (Boolean.TRUE.equals(m.invoke(cfg, WifiConfiguration.SECURITY_TYPE_OPEN))) {
                return "open";
            }
        } catch (Throwable ignored) {
        }
        if (cfg.allowedKeyManagement.get(WifiConfiguration.KeyMgmt.SAE)) {
            return "wpa3";
        }
        if (cfg.allowedKeyManagement.get(WifiConfiguration.KeyMgmt.WPA_PSK)) {
            return "wpa2";
        }
        if (cfg.allowedKeyManagement.get(WifiConfiguration.KeyMgmt.OWE)) {
            return "owe";
        }
        if (cfg.allowedKeyManagement.get(WifiConfiguration.KeyMgmt.WPA_EAP)
                || cfg.allowedKeyManagement.get(WifiConfiguration.KeyMgmt.IEEE8021X)) {
            return "eap";
        }
        return "open";
    }

    private static String securityFromScan(String caps, int[] secTypes) {
        String upper = caps != null ? caps.toUpperCase(Locale.ROOT) : "";
        boolean hasPsk = upper.contains("WPA2-PSK") || upper.contains("WPA-PSK") || upper.contains("PSK+");
        boolean hasSae = upper.contains("SAE");
        boolean hasEap = upper.contains("EAP");
        boolean hasOwe = upper.contains("OWE");
        boolean hasWep = upper.contains("[WEP]");
        if (secTypes != null) {
            for (int t : secTypes) {
                if (t == WifiConfiguration.SECURITY_TYPE_SAE) hasSae = true;
                else if (t == WifiConfiguration.SECURITY_TYPE_PSK) hasPsk = true;
                else if (t == WifiConfiguration.SECURITY_TYPE_OWE) hasOwe = true;
                else if (t == WifiConfiguration.SECURITY_TYPE_WEP) hasWep = true;
                else if (t == WifiConfiguration.SECURITY_TYPE_EAP
                        || t == WifiConfiguration.SECURITY_TYPE_EAP_WPA3_ENTERPRISE
                        || t == WifiConfiguration.SECURITY_TYPE_EAP_WPA3_ENTERPRISE_192_BIT) hasEap = true;
            }
        }
        if (hasEap) return "eap";
        if (hasPsk && hasSae) return "wpa2/wpa3";
        if (hasSae) return "wpa3";
        if (hasPsk) return "wpa2";
        if (hasOwe) return "owe";
        if (hasWep) return "wep";
        return "open";
    }
}
