package com.xiaomi.sheng.sysctrl;

import android.bluetooth.BluetoothA2dp;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothHeadset;
import android.bluetooth.BluetoothHidHost;
import android.bluetooth.BluetoothLeAudio;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanRecord;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelUuid;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.Executor;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/** Controls Android Bluetooth adapter, BLE+classic discovery, HID/Audio profiles, and pairing. */
public final class BluetoothController {
    private static final long DISCOVERY_STALE_MS = 90_000L;
    private static final long LE_SCAN_AUTO_STOP_MS = 25_000L;
    private static final long NOTIFY_THROTTLE_MS = 350L;

    private final Context context;
    private final BluetoothManager bluetoothManager;
    private final BluetoothAdapter adapter;
    private final Handler mainHandler;
    private final Runnable onChanged;

    private volatile BluetoothHidHost hidHostProxy;
    private volatile BluetoothA2dp a2dpProxy;
    private volatile BluetoothHeadset headsetProxy;
    private volatile BluetoothLeAudio leAudioProxy;
    private volatile boolean proxiesRequested = false;

    private final Map<String, DiscoveredEntry> discovered = new ConcurrentHashMap<>();
    private final Set<String> pendingPairAddrs = ConcurrentHashMap.newKeySet();
    private final Set<String> trustedAddrs = ConcurrentHashMap.newKeySet();

    private volatile boolean leScanActive = false;
    private volatile long lastNotifyMs = 0L;
    private volatile boolean notifyPending = false;
    private volatile String lastSignature = "";
    private volatile boolean receiverRegistered = false;

    private final ScanCallback leScanCallback = new ScanCallback() {
        @Override
        public void onScanResult(int callbackType, ScanResult result) {
            recordBleScanResult(result);
        }

        @Override
        public void onBatchScanResults(List<ScanResult> results) {
            if (results != null) {
                for (ScanResult r : results) {
                    recordBleScanResult(r);
                }
            }
        }

        @Override
        public void onScanFailed(int errorCode) {
            leScanActive = false;
            requestNotify();
        }
    };

    private final Runnable autoStopLeScanTask = () -> stopLeScanOnly();

    private static final class DiscoveredEntry {
        final String address;
        String name = "";
        int rssi = -127;
        int btClass = 0;
        int appearance = 0;
        int devType = 0;
        String addrType = "";
        boolean fromBleScan = false;
        final Set<String> uuids = Collections.synchronizedSet(new LinkedHashSet<>());
        long lastSeenMs = 0L;

        DiscoveredEntry(String address) {
            this.address = address;
        }
    }

    public BluetoothController(Context ctx, Executor callbackExecutor, Runnable onChanged) {
        this.context = ctx;
        this.bluetoothManager = ctx.getSystemService(BluetoothManager.class);
        this.adapter = bluetoothManager != null ? bluetoothManager.getAdapter() : BluetoothAdapter.getDefaultAdapter();
        this.mainHandler = new Handler(Looper.getMainLooper());
        this.onChanged = onChanged;
        registerCallbacks(callbackExecutor);
        ensureProfileProxies();
    }

    private void registerCallbacks(Executor executor) {
        if (adapter != null) {
            try {
                adapter.registerBluetoothConnectionCallback(executor,
                        new BluetoothAdapter.BluetoothConnectionCallback() {
                            @Override
                            public void onDeviceConnected(BluetoothDevice device) {
                                requestNotify();
                            }

                            @Override
                            public void onDeviceDisconnected(BluetoothDevice device, int reason) {
                                requestNotify();
                            }
                        });
            } catch (Throwable ignored) {
            }
        }
        try {
            IntentFilter filter = new IntentFilter();
            filter.setPriority(IntentFilter.SYSTEM_HIGH_PRIORITY);
            filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
            filter.addAction(BluetoothAdapter.ACTION_SCAN_MODE_CHANGED);
            filter.addAction(BluetoothAdapter.ACTION_DISCOVERY_STARTED);
            filter.addAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED);
            filter.addAction(BluetoothDevice.ACTION_FOUND);
            filter.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
            filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
            filter.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
            filter.addAction(BluetoothDevice.ACTION_PAIRING_REQUEST);
            filter.addAction(BluetoothDevice.ACTION_BATTERY_LEVEL_CHANGED);
            context.registerReceiver(new BroadcastReceiver() {
                @Override
                public void onReceive(Context c, Intent intent) {
                    handleBroadcast(intent);
                }
            }, filter, Context.RECEIVER_EXPORTED);
            receiverRegistered = true;
        } catch (Throwable ignored) {
        }
    }

    public boolean isReceiverRegistered() {
        return receiverRegistered;
    }

    private void handleBroadcast(Intent intent) {
        if (intent == null || intent.getAction() == null) {
            return;
        }
        String action = intent.getAction();
        BluetoothDevice dev = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE, BluetoothDevice.class);
        if (BluetoothDevice.ACTION_FOUND.equals(action) && dev != null) {
            String addr = normalizeMac(dev.getAddress());
            if (!addr.isEmpty()) {
                DiscoveredEntry e = discovered.computeIfAbsent(addr, DiscoveredEntry::new);
                e.lastSeenMs = System.currentTimeMillis();
                String n = intent.getStringExtra(BluetoothDevice.EXTRA_NAME);
                if (n != null && !n.isEmpty()) {
                    e.name = n;
                } else if (dev.getName() != null && !dev.getName().isEmpty()) {
                    e.name = dev.getName();
                }
                short rssi = intent.getShortExtra(BluetoothDevice.EXTRA_RSSI, (short) -127);
                if (rssi != -127) {
                    e.rssi = rssi;
                }
                BluetoothClass bc = intent.getParcelableExtra(BluetoothDevice.EXTRA_CLASS, BluetoothClass.class);
                if (bc != null && bc.getDeviceClass() != 0) {
                    e.btClass = bc.getDeviceClass();
                }
                if (dev.getType() != BluetoothDevice.DEVICE_TYPE_UNKNOWN) {
                    e.devType = dev.getType();
                }
                requestNotifyThrottled();
            }
        } else if (BluetoothDevice.ACTION_PAIRING_REQUEST.equals(action) && dev != null) {
            int variant = intent.getIntExtra(BluetoothDevice.EXTRA_PAIRING_VARIANT, -1);
            if (variant == BluetoothDevice.PAIRING_VARIANT_CONSENT
                    || variant == BluetoothDevice.PAIRING_VARIANT_PASSKEY_CONFIRMATION) {
                String addr = normalizeMac(dev.getAddress());
                if (pendingPairAddrs.contains(addr) || variant == BluetoothDevice.PAIRING_VARIANT_CONSENT) {
                    try {
                        dev.setPairingConfirmation(true);
                    } catch (Throwable ignored) {
                    }
                }
            }
            requestNotify();
        } else if (BluetoothAdapter.ACTION_STATE_CHANGED.equals(action)) {
            int st = intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, BluetoothAdapter.ERROR);
            if (st == BluetoothAdapter.STATE_ON) {
                proxiesRequested = false;
                ensureProfileProxies();
            } else if (st == BluetoothAdapter.STATE_OFF) {
                leScanActive = false;
                clearProxies();
            }
            requestNotify();
        } else if (BluetoothDevice.ACTION_BOND_STATE_CHANGED.equals(action) && dev != null) {
            int bondState = intent.getIntExtra(BluetoothDevice.EXTRA_BOND_STATE, BluetoothDevice.BOND_NONE);
            String addr = normalizeMac(dev.getAddress());
            if (bondState == BluetoothDevice.BOND_BONDED) {
                pendingPairAddrs.remove(addr);
                trustedAddrs.add(addr);
            } else if (bondState == BluetoothDevice.BOND_NONE) {
                pendingPairAddrs.remove(addr);
            }
            requestNotify();
        } else {
            requestNotify();
        }
    }

    private void ensureProfileProxies() {
        if (adapter == null || !adapter.isEnabled()) {
            return;
        }
        if (proxiesRequested && hidHostProxy != null) {
            return;
        }
        proxiesRequested = true;
        int[] profiles = {
            BluetoothProfile.HID_HOST,
            BluetoothProfile.A2DP,
            BluetoothProfile.HEADSET,
            BluetoothProfile.LE_AUDIO
        };
        for (int profile : profiles) {
            try {
                adapter.getProfileProxy(context, new BluetoothProfile.ServiceListener() {
                    @Override
                    public void onServiceConnected(int p, BluetoothProfile proxy) {
                        if (p == BluetoothProfile.HID_HOST) hidHostProxy = (BluetoothHidHost) proxy;
                        else if (p == BluetoothProfile.A2DP) a2dpProxy = (BluetoothA2dp) proxy;
                        else if (p == BluetoothProfile.HEADSET) headsetProxy = (BluetoothHeadset) proxy;
                        else if (p == BluetoothProfile.LE_AUDIO) leAudioProxy = (BluetoothLeAudio) proxy;
                        requestNotify();
                    }

                    @Override
                    public void onServiceDisconnected(int p) {
                        if (p == BluetoothProfile.HID_HOST) hidHostProxy = null;
                        else if (p == BluetoothProfile.A2DP) a2dpProxy = null;
                        else if (p == BluetoothProfile.HEADSET) headsetProxy = null;
                        else if (p == BluetoothProfile.LE_AUDIO) leAudioProxy = null;
                        requestNotify();
                    }
                }, profile);
            } catch (Throwable ignored) {
            }
        }
    }

    private void clearProxies() {
        hidHostProxy = null;
        a2dpProxy = null;
        headsetProxy = null;
        leAudioProxy = null;
        proxiesRequested = false;
    }

    private void recordBleScanResult(ScanResult result) {
        if (result == null || result.getDevice() == null) {
            return;
        }
        BluetoothDevice dev = result.getDevice();
        String addr = normalizeMac(dev.getAddress());
        if (addr.isEmpty()) {
            return;
        }
        boolean isNew = !discovered.containsKey(addr);
        DiscoveredEntry e = discovered.computeIfAbsent(addr, DiscoveredEntry::new);
        e.lastSeenMs = System.currentTimeMillis();
        e.fromBleScan = true;
        int rssi = result.getRssi();
        if (rssi != 0 && rssi > -127) {
            e.rssi = rssi;
        }
        ScanRecord sr = result.getScanRecord();
        String name = null;
        if (sr != null && sr.getDeviceName() != null && !sr.getDeviceName().isEmpty()) {
            name = sr.getDeviceName();
        } else if (dev.getName() != null && !dev.getName().isEmpty()) {
            name = dev.getName();
        }
        if (name != null && !name.equals(e.name)) {
            e.name = name;
            isNew = true;
        }
        if (sr != null) {
            List<ParcelUuid> uuids = sr.getServiceUuids();
            if (uuids != null) {
                for (ParcelUuid pu : uuids) {
                    if (pu != null && pu.getUuid() != null) {
                        e.uuids.add(pu.getUuid().toString().toLowerCase(Locale.ROOT));
                    }
                }
            }
            int app = parseBleAppearance(sr.getBytes());
            if (app > 0) {
                e.appearance = app;
            }
        }
        int dt = dev.getType();
        if (dt != BluetoothDevice.DEVICE_TYPE_UNKNOWN) {
            e.devType = dt;
        } else if (e.devType == 0) {
            e.devType = BluetoothDevice.DEVICE_TYPE_LE;
        }
        int at = dev.getAddressType();
        if (at == BluetoothDevice.ADDRESS_TYPE_RANDOM) {
            e.addrType = "random";
        } else if (at == BluetoothDevice.ADDRESS_TYPE_PUBLIC) {
            e.addrType = "public";
        }
        if (isNew) {
            requestNotifyThrottled();
        }
    }

    private static int parseBleAppearance(byte[] scanRecord) {
        if (scanRecord == null) {
            return 0;
        }
        int i = 0;
        while (i < scanRecord.length) {
            int len = scanRecord[i] & 0xff;
            if (len == 0 || i + len >= scanRecord.length) {
                break;
            }
            int type = scanRecord[i + 1] & 0xff;
            if (type == 0x19 && len >= 3) {
                int lo = scanRecord[i + 2] & 0xff;
                int hi = scanRecord[i + 3] & 0xff;
                return lo | (hi << 8);
            }
            i += len + 1;
        }
        return 0;
    }

    private void requestNotify() {
        if (onChanged != null) {
            onChanged.run();
        }
    }

    private void requestNotifyThrottled() {
        long now = System.currentTimeMillis();
        if (now - lastNotifyMs >= NOTIFY_THROTTLE_MS) {
            lastNotifyMs = now;
            requestNotify();
        } else if (!notifyPending) {
            notifyPending = true;
            mainHandler.postDelayed(() -> {
                notifyPending = false;
                lastNotifyMs = System.currentTimeMillis();
                requestNotify();
            }, NOTIFY_THROTTLE_MS);
        }
    }

    public boolean isActiveWork() {
        if (adapter == null) {
            return false;
        }
        try {
            return leScanActive || adapter.isDiscovering() || !pendingPairAddrs.isEmpty();
        } catch (Throwable ignored) {
            return false;
        }
    }

    public boolean pollCheckChanged() {
        if (adapter != null && adapter.isEnabled()) {
            ensureProfileProxies();
        }
        String sig = computeQuickSignature();
        if (!sig.equals(lastSignature)) {
            lastSignature = sig;
            return true;
        }
        return false;
    }

    private String computeQuickSignature() {
        if (adapter == null) {
            return "no_bt";
        }
        try {
            int st = adapter.getState();
            boolean en = adapter.isEnabled();
            int sm = adapter.getScanMode();
            boolean disc = leScanActive || (en && adapter.isDiscovering());
            String name = adapter.getName();
            StringBuilder sb = new StringBuilder();
            sb.append(st).append('|').append(en).append('|').append(sm).append('|').append(disc)
                    .append('|').append(name != null ? name : "");
            if (en) {
                Set<BluetoothDevice> bonded = adapter.getBondedDevices();
                if (bonded != null) {
                    List<String> items = new ArrayList<>();
                    for (BluetoothDevice d : bonded) {
                        items.add(normalizeMac(d.getAddress()) + ":" + isDeviceConnected(d) + ":"
                                + d.getBatteryLevel() + ":" + d.getAlias());
                    }
                    Collections.sort(items);
                    for (String it : items) {
                        sb.append(';').append(it);
                    }
                }
            }
            sb.append("#d=").append(discovered.size());
            return sb.toString();
        } catch (Throwable t) {
            return "err:" + t.getMessage();
        }
    }

    public JSONObject getStatusJson() throws JSONException {
        JSONObject res = new JSONObject();
        ShellHelper.BtConfigData btConfig = ShellHelper.parseBtConfig();
        if (adapter == null) {
            res.put("available", false);
            res.put("powered", false);
            res.put("state", BluetoothAdapter.STATE_OFF);
            res.put("devices", new JSONArray());
            return res;
        }

        boolean powered = adapter.isEnabled();
        int state = adapter.getState();
        if (powered) {
            ensureProfileProxies();
        }

        String addr = "";
        try {
            addr = adapter.getAddress();
        } catch (Throwable ignored) {
        }
        if (addr == null || addr.isEmpty() || "02:00:00:00:00:00".equals(addr)) {
            addr = btConfig.adapterAddress;
        }
        addr = normalizeMac(addr);
        String name = "";
        try {
            name = adapter.getName();
        } catch (Throwable ignored) {
        }
        int scanMode = BluetoothAdapter.SCAN_MODE_NONE;
        try {
            scanMode = adapter.getScanMode();
        } catch (Throwable ignored) {
        }
        long discTimeout = 120L;
        try {
            Duration d = adapter.getDiscoverableTimeout();
            if (d != null) {
                discTimeout = d.toSeconds();
            }
        } catch (Throwable ignored) {
        }
        boolean discovering = leScanActive || (powered && safeIsDiscovering());

        res.put("available", true);
        res.put("powered", powered);
        res.put("state", state);
        res.put("address", addr);
        res.put("name", name != null ? name : "Android");
        res.put("alias", name != null ? name : "Android");
        res.put("discoverable", scanMode == BluetoothAdapter.SCAN_MODE_CONNECTABLE_DISCOVERABLE);
        res.put("discoverableTimeout", discTimeout);
        res.put("pairable", scanMode != BluetoothAdapter.SCAN_MODE_NONE);
        res.put("discovering", discovering);

        pruneStaleDiscovered(discovering);

        Map<String, BluetoothDevice> deviceMap = new LinkedHashMap<>();
        if (powered) {
            try {
                Set<BluetoothDevice> bonded = adapter.getBondedDevices();
                if (bonded != null) {
                    for (BluetoothDevice d : bonded) {
                        String m = normalizeMac(d.getAddress());
                        if (!m.isEmpty()) {
                            deviceMap.put(m, d);
                        }
                    }
                }
            } catch (Throwable ignored) {
            }
        }
        for (String m : discovered.keySet()) {
            if (!deviceMap.containsKey(m)) {
                try {
                    deviceMap.put(m, adapter.getRemoteDevice(m));
                } catch (Throwable ignored) {
                }
            }
        }

        JSONArray devicesArr = new JSONArray();
        for (Map.Entry<String, BluetoothDevice> entry : deviceMap.entrySet()) {
            String devAddr = entry.getKey();
            BluetoothDevice dev = entry.getValue();
            DiscoveredEntry disc = discovered.get(devAddr);
            ShellHelper.BtConfigDevice cfg = btConfig.devices.get(devAddr);
            devicesArr.put(buildDeviceJson(devAddr, dev, disc, cfg, powered));
        }
        res.put("devices", devicesArr);
        lastSignature = computeQuickSignature();
        return res;
    }

    private boolean safeIsDiscovering() {
        try {
            return adapter.isDiscovering();
        } catch (Throwable ignored) {
            return false;
        }
    }

    private void pruneStaleDiscovered(boolean discovering) {
        if (discovering) {
            return;
        }
        long now = System.currentTimeMillis();
        discovered.entrySet().removeIf(e -> (now - e.getValue().lastSeenMs) > DISCOVERY_STALE_MS);
    }

    private JSONObject buildDeviceJson(
            String devAddr,
            BluetoothDevice dev,
            DiscoveredEntry disc,
            ShellHelper.BtConfigDevice cfg,
            boolean adapterPowered) throws JSONException {
        JSONObject o = new JSONObject();
        o.put("address", devAddr);

        String name = "";
        try {
            if (dev.getName() != null) name = dev.getName();
        } catch (Throwable ignored) {
        }
        if (name.isEmpty() && cfg != null && !cfg.name.isEmpty()) {
            name = cfg.name;
        }
        if (name.isEmpty() && disc != null && !disc.name.isEmpty()) {
            name = disc.name;
        }

        String alias = "";
        try {
            if (dev.getAlias() != null) alias = dev.getAlias();
        } catch (Throwable ignored) {
        }
        if (alias.isEmpty()) {
            alias = !name.isEmpty() ? name : devAddr;
        }

        int devType = 0;
        try {
            devType = dev.getType();
        } catch (Throwable ignored) {
        }
        if (devType == 0 && cfg != null && cfg.devType != 0) devType = cfg.devType;
        if (devType == 0 && disc != null && disc.devType != 0) devType = disc.devType;

        String addrType = "public";
        if (cfg != null && cfg.addrType == 1) {
            addrType = "random";
        } else if (cfg != null && cfg.addrType == 0) {
            addrType = "public";
        } else if (disc != null && !disc.addrType.isEmpty()) {
            addrType = disc.addrType;
        } else {
            try {
                if (dev.getAddressType() == BluetoothDevice.ADDRESS_TYPE_RANDOM) {
                    addrType = "random";
                }
            } catch (Throwable ignored) {
            }
        }

        int btClass = 0;
        try {
            BluetoothClass bc = dev.getBluetoothClass();
            if (bc != null) btClass = bc.getDeviceClass();
        } catch (Throwable ignored) {
        }
        if (btClass == 0 && cfg != null && cfg.btClass != 0) btClass = cfg.btClass;
        if (btClass == 0 && disc != null && disc.btClass != 0) btClass = disc.btClass;

        int appearance = (cfg != null && cfg.appearance != 0) ? cfg.appearance : (disc != null ? disc.appearance : 0);

        Set<String> uuids = new LinkedHashSet<>();
        try {
            ParcelUuid[] pu = dev.getUuids();
            if (pu != null) {
                for (ParcelUuid u : pu) {
                    if (u != null && u.getUuid() != null) {
                        uuids.add(u.getUuid().toString().toLowerCase(Locale.ROOT));
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        if (cfg != null) uuids.addAll(cfg.uuids);
        if (disc != null) uuids.addAll(disc.uuids);

        int bondState = BluetoothDevice.BOND_NONE;
        try {
            bondState = dev.getBondState();
        } catch (Throwable ignored) {
        }
        boolean bonded = (bondState == BluetoothDevice.BOND_BONDED);
        boolean connected = adapterPowered && isDeviceConnected(dev);
        int battery = -1;
        try {
            battery = dev.getBatteryLevel();
        } catch (Throwable ignored) {
        }
        if (battery < 0 || battery > 100) {
            battery = -1;
        }
        String icon = resolveIcon(btClass, appearance, uuids);

        o.put("addrType", addrType);
        o.put("name", !name.isEmpty() ? name : alias);
        o.put("alias", alias);
        o.put("devType", devType);
        o.put("btClass", btClass);
        o.put("appearance", appearance);
        o.put("icon", icon);
        o.put("paired", bonded);
        o.put("bonded", bonded);
        o.put("bonding", bondState == BluetoothDevice.BOND_BONDING);
        o.put("trusted", bonded || trustedAddrs.contains(devAddr));
        o.put("connected", connected);
        if (disc != null && disc.rssi > -127) {
            o.put("rssi", disc.rssi);
        } else {
            o.put("rssi", JSONObject.NULL);
        }
        o.put("battery", battery);
        JSONArray uarr = new JSONArray();
        for (String u : uuids) {
            uarr.put(u);
        }
        o.put("uuids", uarr);
        return o;
    }

    private boolean isDeviceConnected(BluetoothDevice dev) {
        try {
            if (dev.isConnected()) {
                return true;
            }
        } catch (Throwable ignored) {
        }
        BluetoothHidHost hid = hidHostProxy;
        if (hid != null) {
            try {
                if (hid.getConnectionState(dev) == BluetoothProfile.STATE_CONNECTED) return true;
            } catch (Throwable ignored) {
            }
        }
        BluetoothA2dp a2dp = a2dpProxy;
        if (a2dp != null) {
            try {
                if (a2dp.getConnectionState(dev) == BluetoothProfile.STATE_CONNECTED) return true;
            } catch (Throwable ignored) {
            }
        }
        BluetoothHeadset hfp = headsetProxy;
        if (hfp != null) {
            try {
                if (hfp.getConnectionState(dev) == BluetoothProfile.STATE_CONNECTED) return true;
            } catch (Throwable ignored) {
            }
        }
        BluetoothLeAudio lea = leAudioProxy;
        if (lea != null) {
            try {
                if (lea.getConnectionState(dev) == BluetoothProfile.STATE_CONNECTED) return true;
            } catch (Throwable ignored) {
            }
        }
        if (bluetoothManager != null) {
            try {
                if (bluetoothManager.getConnectionState(dev, BluetoothProfile.GATT) == BluetoothProfile.STATE_CONNECTED) {
                    return true;
                }
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    private static String resolveIcon(int btClass, int appearance, Set<String> uuids) {
        if (appearance == 961) return "input-keyboard";
        if (appearance == 962) return "input-mouse";
        if (appearance == 963 || appearance == 964) return "input-gaming";
        if (appearance == 960) return "input-keyboard";
        int major = btClass & 0x1F00;
        int minor = btClass & 0x00FC;
        if (major == 0x0500) {
            if ((minor & 0x40) != 0 && (minor & 0x80) != 0) return "input-keyboard";
            if ((minor & 0x40) != 0) return "input-keyboard";
            if ((minor & 0x80) != 0) return "input-mouse";
            return "input-gaming";
        }
        if (major == 0x0400) {
            if (minor == 0x04 || minor == 0x08 || minor == 0x10) return "audio-headset";
            if (minor == 0x18) return "audio-headphones";
            return "audio-card";
        }
        if (major == 0x0200) return "phone";
        if (major == 0x0100) return "computer";
        for (String u : uuids) {
            if (u.startsWith("00001812") || u.startsWith("00001124")) return "input-gaming";
            if (u.startsWith("0000110b") || u.startsWith("0000111e") || u.startsWith("0000184e")) return "audio-headphones";
        }
        return "";
    }

    public JSONObject setPowered(boolean powered) throws JSONException {
        if (adapter == null) {
            throw new IllegalStateException("BluetoothAdapter unavailable");
        }
        boolean ok;
        if (powered) {
            ok = adapter.enable();
            if (!ok) {
                ShellHelper.CmdResult res = ShellHelper.runCmd(5000, "cmd", "bluetooth_manager", "enable");
                ok = (res.exitCode == 0);
            }
            if (ok) {
                mainHandler.postDelayed(this::ensureProfileProxies, 800);
            }
        } else {
            stopLeScanOnly();
            ok = adapter.disable();
            if (!ok) {
                ShellHelper.CmdResult res = ShellHelper.runCmd(5000, "cmd", "bluetooth_manager", "disable");
                ok = (res.exitCode == 0);
            }
        }
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("powered", powered);
        out.put("accepted", ok);
        return out;
    }

    public JSONObject setDiscoverable(boolean discoverable, int timeoutSec) throws JSONException {
        if (adapter == null) {
            throw new IllegalStateException("BluetoothAdapter unavailable");
        }
        if (!adapter.isEnabled()) {
            throw new IllegalStateException("Bluetooth adapter is disabled");
        }
        int status;
        if (discoverable) {
            if (timeoutSec >= 0) {
                adapter.setDiscoverableTimeout(Duration.ofSeconds(timeoutSec));
            }
            status = adapter.setScanMode(BluetoothAdapter.SCAN_MODE_CONNECTABLE_DISCOVERABLE);
        } else {
            status = adapter.setScanMode(BluetoothAdapter.SCAN_MODE_CONNECTABLE);
        }
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("discoverable", discoverable);
        out.put("status", status);
        return out;
    }

    public JSONObject setName(String name) throws JSONException {
        if (adapter == null) {
            throw new IllegalStateException("BluetoothAdapter unavailable");
        }
        boolean ok = adapter.setName(name);
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("ok", ok);
        return out;
    }

    public JSONObject startDiscovery() throws JSONException {
        if (adapter == null || !adapter.isEnabled()) {
            throw new IllegalStateException("Bluetooth adapter is not powered on");
        }
        boolean classicOk = false;
        try {
            classicOk = adapter.startDiscovery();
        } catch (Throwable ignored) {
        }
        boolean leOk = false;
        try {
            BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
            if (scanner != null) {
                stopLeScanOnly();
                ScanSettings settings = new ScanSettings.Builder()
                        .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                        .build();
                scanner.startScan(Collections.emptyList(), settings, leScanCallback);
                leScanActive = true;
                mainHandler.removeCallbacks(autoStopLeScanTask);
                mainHandler.postDelayed(autoStopLeScanTask, LE_SCAN_AUTO_STOP_MS);
                leOk = true;
            }
        } catch (Throwable ignored) {
        }
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("classicStarted", classicOk);
        out.put("leStarted", leOk);
        return out;
    }

    public JSONObject stopDiscovery() throws JSONException {
        boolean classicStopped = false;
        if (adapter != null) {
            try {
                classicStopped = adapter.cancelDiscovery();
            } catch (Throwable ignored) {
            }
        }
        stopLeScanOnly();
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("stopped", true);
        out.put("classicStopped", classicStopped);
        return out;
    }

    private void stopLeScanOnly() {
        mainHandler.removeCallbacks(autoStopLeScanTask);
        if (!leScanActive) {
            return;
        }
        leScanActive = false;
        if (adapter != null) {
            try {
                BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
                if (scanner != null) {
                    scanner.stopScan(leScanCallback);
                }
            } catch (Throwable ignored) {
            }
        }
    }

    public JSONObject pair(String addr) throws JSONException {
        BluetoothDevice dev = requireDevice(addr);
        String mac = normalizeMac(dev.getAddress());
        if (dev.getBondState() == BluetoothDevice.BOND_BONDED) {
            JSONObject out = new JSONObject();
            out.put("alreadyBonded", true);
            return out;
        }
        pendingPairAddrs.add(mac);
        DiscoveredEntry disc = discovered.get(mac);
        int devType = dev.getType();
        if (devType == 0 && disc != null) {
            devType = disc.devType;
        }
        boolean useLe = (devType == BluetoothDevice.DEVICE_TYPE_LE)
                || (devType == BluetoothDevice.DEVICE_TYPE_DUAL && disc != null && disc.fromBleScan)
                || (disc != null && disc.fromBleScan && devType != BluetoothDevice.DEVICE_TYPE_CLASSIC);
        boolean ok;
        if (useLe) {
            ok = dev.createBond(BluetoothDevice.TRANSPORT_LE);
        } else {
            ok = dev.createBond();
        }
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("address", mac);
        out.put("transport", useLe ? "le" : "auto");
        out.put("initiated", ok);
        return out;
    }

    public JSONObject cancelPair(String addr) throws JSONException {
        BluetoothDevice dev = requireDevice(addr);
        pendingPairAddrs.remove(normalizeMac(dev.getAddress()));
        boolean ok = dev.cancelBondProcess();
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("canceled", ok);
        return out;
    }

    private boolean invokeProfileAction(BluetoothProfile proxy, String action, BluetoothDevice dev) {
        if (proxy == null || dev == null) {
            return false;
        }
        try {
            Object res = proxy.getClass().getMethod(action, BluetoothDevice.class).invoke(proxy, dev);
            if (res instanceof Boolean) {
                return (Boolean) res;
            }
            return true;
        } catch (Throwable ignored) {
        }
        try {
            int policy = "connect".equals(action)
                    ? BluetoothProfile.CONNECTION_POLICY_ALLOWED
                    : BluetoothProfile.CONNECTION_POLICY_FORBIDDEN;
            Object res = proxy.getClass()
                    .getMethod("setConnectionPolicy", BluetoothDevice.class, int.class)
                    .invoke(proxy, dev, policy);
            return res instanceof Boolean && (Boolean) res;
        } catch (Throwable ignored) {
            return false;
        }
    }

    public JSONObject connect(String addr) throws JSONException {
        BluetoothDevice dev = requireDevice(addr);
        ensureProfileProxies();
        int ret = -1;
        try {
            ret = dev.connect();
        } catch (Throwable ignored) {
        }
        boolean hidOk = invokeProfileAction(hidHostProxy, "connect", dev);
        boolean audioOk = false;
        if (hasAudioProfile(dev)) {
            audioOk |= invokeProfileAction(a2dpProxy, "connect", dev);
            audioOk |= invokeProfileAction(headsetProxy, "connect", dev);
            audioOk |= invokeProfileAction(leAudioProxy, "connect", dev);
        }
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("deviceConnect", ret);
        out.put("hidConnect", hidOk);
        out.put("audioConnect", audioOk);
        return out;
    }

    public JSONObject disconnect(String addr) throws JSONException {
        BluetoothDevice dev = requireDevice(addr);
        boolean hidOk = invokeProfileAction(hidHostProxy, "disconnect", dev);
        invokeProfileAction(a2dpProxy, "disconnect", dev);
        invokeProfileAction(headsetProxy, "disconnect", dev);
        invokeProfileAction(leAudioProxy, "disconnect", dev);
        int ret = -1;
        try {
            ret = dev.disconnect();
        } catch (Throwable ignored) {
        }
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("deviceDisconnect", ret);
        out.put("hidDisconnect", hidOk);
        return out;
    }

    public JSONObject remove(String addr) throws JSONException {
        BluetoothDevice dev = requireDevice(addr);
        String mac = normalizeMac(dev.getAddress());
        pendingPairAddrs.remove(mac);
        trustedAddrs.remove(mac);
        discovered.remove(mac);
        boolean ok = true;
        if (dev.getBondState() != BluetoothDevice.BOND_NONE) {
            ok = dev.removeBond();
        }
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("removed", ok);
        return out;
    }

    public JSONObject setAlias(String addr, String alias) throws JSONException {
        BluetoothDevice dev = requireDevice(addr);
        int res = dev.setAlias(alias);
        requestNotify();
        JSONObject out = new JSONObject();
        out.put("status", res);
        return out;
    }

    public JSONObject setTrusted(String addr, boolean trusted) throws JSONException {
        String mac = normalizeMac(addr);
        if (mac.isEmpty()) {
            throw new IllegalArgumentException("Invalid Bluetooth address");
        }
        if (trusted) trustedAddrs.add(mac);
        else trustedAddrs.remove(mac);
        JSONObject out = new JSONObject();
        out.put("trusted", trusted);
        return out;
    }

    private boolean hasAudioProfile(BluetoothDevice dev) {
        BluetoothClass bc = dev.getBluetoothClass();
        if (bc != null && bc.getMajorDeviceClass() == BluetoothClass.Device.Major.AUDIO_VIDEO) {
            return true;
        }
        ParcelUuid[] pu = dev.getUuids();
        if (pu != null) {
            for (ParcelUuid u : pu) {
                String s = u.toString().toLowerCase(Locale.ROOT);
                if (s.startsWith("0000110b") || s.startsWith("0000111e")
                        || s.startsWith("00001108") || s.startsWith("0000184e")) {
                    return true;
                }
            }
        }
        return false;
    }

    private BluetoothDevice requireDevice(String addr) {
        if (adapter == null) {
            throw new IllegalStateException("BluetoothAdapter unavailable");
        }
        String mac = normalizeMac(addr);
        if (!ShellHelper.isMac(mac)) {
            throw new IllegalArgumentException("Invalid Bluetooth address: " + addr);
        }
        return adapter.getRemoteDevice(mac);
    }

    private static String normalizeMac(String s) {
        if (s == null) {
            return "";
        }
        return s.trim().toUpperCase(Locale.ROOT);
    }
}
