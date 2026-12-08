package com.xiaomi.sheng.extdisplay;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.service.quicksettings.TileService;

public class StateReceiver extends BroadcastReceiver {
    private static final String CHANNEL_ID = "sheng_ext_display";
    private static final int NOTIF_ID = 6042;

    @Override
    public void onReceive(Context context, Intent intent) {
        if (intent == null || intent.getAction() == null) return;
        String action = intent.getAction();

        if (StateStore.ACTION_HIDE_OSD.equals(action)) {
            ExtOsdManager.get(context).dismissImmediate();
            return;
        }

        if (StateStore.ACTION_SHOW_OSD.equals(action)) {
            String type = intent.getStringExtra("type");
            int displayId = intent.getIntExtra("display_id", -1);
            boolean hasValue = intent.hasExtra("value");
            int value = intent.getIntExtra("value", -1);
            boolean hasMuted = intent.hasExtra("muted");
            boolean muted = intent.getBooleanExtra("muted", false);
            String target = intent.getStringExtra("target");
            String label = intent.getStringExtra("label");
            String backend = intent.getStringExtra("backend");
            ExtOsdManager.get(context).showOsd(
                    type, displayId, value, hasValue, muted, hasMuted, target, label, backend);
            return;
        }

        if (StateStore.ACTION_DESKTOP_MODE_CHANGED.equals(action)) {
            if (intent.getBooleanExtra("local_relay", false)) {
                return;
            }
            TileService.requestListeningState(
                    context, new ComponentName(context, DesktopModeTileService.class));
            Intent local = new Intent(StateStore.ACTION_DESKTOP_MODE_CHANGED);
            local.setPackage(context.getPackageName());
            local.putExtra("local_relay", true);
            context.sendBroadcast(local);
            return;
        }

        if (Intent.ACTION_BOOT_COMPLETED.equals(action)) {
            if (!StateStore.readState(context).connected) {
                cancelNotification(context);
            }
            ExtDisplaySummaryProvider.notifyChanged(context);
            TileService.requestListeningState(
                    context, new ComponentName(context, ExtDisplayTileService.class));
            TileService.requestListeningState(
                    context, new ComponentName(context, DesktopModeTileService.class));
            return;
        }

        if (StateStore.ACTION_SET_MODE.equals(action)) {
            String mode = intent.getStringExtra("mode");
            String freq = intent.getStringExtra("freq");
            String targetMode = intent.getStringExtra("target_mode");
            String primary = intent.getStringExtra("primary");
            String cmdAction = intent.getStringExtra("action");
            Integer extBrightness = intent.hasExtra("ext_brightness")
                    ? intent.getIntExtra("ext_brightness", 100)
                    : null;
            if (cmdAction != null && !cmdAction.isEmpty()) {
                StateStore.writeCommand(context, null, null, null, null, null, cmdAction);
            } else if (StateStore.isValidMode(mode)
                    || StateStore.isValidFreq(freq)
                    || StateStore.isValidTargetMode(targetMode)
                    || StateStore.isValidPrimary(primary)
                    || extBrightness != null) {
                StateStore.writeCommand(context, mode, freq, targetMode, primary, extBrightness, null);
            }
            return;
        }

        if (StateStore.ACTION_STATE_CHANGED.equals(action)) {
            TileService.requestListeningState(
                    context, new ComponentName(context, ExtDisplayTileService.class));
            TileService.requestListeningState(
                    context, new ComponentName(context, DesktopModeTileService.class));
            ExtDisplaySummaryProvider.notifyChanged(context);

            // Immediately dismiss Android OSD whenever Linux enters foreground or DP disconnects
            StateStore.DisplayState st = StateStore.readState(context);
            if (intent.getBooleanExtra("linux_foreground", false) || st.linuxForeground) {
                ExtOsdManager.get(context).dismissImmediate();
            }
            if ((intent.hasExtra("connected") && !intent.getBooleanExtra("connected", false))
                    || !st.connected) {
                ExtOsdManager.get(context).dismissImmediate();
                cancelNotification(context);
                return;
            }
            updateNotification(context);
        }
    }

    public static void cancelNotification(Context context) {
        if (context == null) return;
        NotificationManager nm = context.getSystemService(NotificationManager.class);
        if (nm != null) {
            nm.cancel(NOTIF_ID);
        }
    }

    public static void updateNotification(Context context) {
        NotificationManager nm = context.getSystemService(NotificationManager.class);
        if (nm == null) return;

        StateStore.DisplayState st = StateStore.readState(context);
        if (!st.connected) {
            nm.cancel(NOTIF_ID);
            return;
        }

        NotificationChannel ch = new NotificationChannel(
                CHANNEL_ID,
                context.getString(R.string.channel_name),
                NotificationManager.IMPORTANCE_LOW);
        ch.setShowBadge(false);
        nm.createNotificationChannel(ch);

        Intent openIntent = new Intent(context, MainActivity.class);
        openIntent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        PendingIntent contentPi = PendingIntent.getActivity(
                context, 2000, openIntent,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

        String monitorName = StateStore.monitorDisplayName(st);
        String spec = StateStore.formatActiveResHz(st);
        String specPart = spec.isEmpty() ? "" : (" · " + spec);
        String title = "外接显示：" + StateStore.modeLabel(st.mode);
        if (StateStore.isExternalPrimaryEffective(st)) {
            title += "（外接为主屏）";
        }
        String detail;
        if (StateStore.MODE_DISABLED.equals(st.mode)) {
            detail = monitorName + " · 视频已关闭（点此切换模式）";
        } else if (st.internalOff) {
            detail = monitorName + specPart + " · 平板屏幕已关闭（拔线自动恢复）";
        } else {
            detail = monitorName + specPart + " · 亮度 " + st.extBrightness + "%";
        }

        Notification.Builder nb = new Notification.Builder(context, CHANNEL_ID)
                .setSmallIcon(R.drawable.ic_ext_display)
                .setContentTitle(title)
                .setContentText(detail)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setContentIntent(contentPi);

        if (st.internalOff) {
            nb.addAction(makeModeAction(context, 2001, "恢复平板", StateStore.MODE_EXTEND, "restore_internal"));
            nb.addAction(makeModeAction(context, 2002, "镜像", StateStore.MODE_MIRROR, null));
            nb.addAction(makeModeAction(context, 2003, "不使用", StateStore.MODE_DISABLED, null));
        } else {
            nb.addAction(makeModeAction(context, 2011, "镜像", StateStore.MODE_MIRROR, null));
            nb.addAction(makeModeAction(context, 2012, "拓展", StateStore.MODE_EXTEND, null));
            nb.addAction(makeModeAction(context, 2013, "仅外接", StateStore.MODE_EXTERNAL_ONLY, null));
        }

        nm.notify(NOTIF_ID, nb.build());
    }

    private static Notification.Action makeModeAction(
            Context ctx, int reqCode, String label, String mode, String action) {
        Intent i = new Intent(ctx, StateReceiver.class);
        i.setAction(StateStore.ACTION_SET_MODE);
        if (mode != null) i.putExtra("mode", mode);
        if (action != null) i.putExtra("action", action);
        PendingIntent pi = PendingIntent.getBroadcast(
                ctx, reqCode, i,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Action.Builder(null, label, pi).build();
    }
}
