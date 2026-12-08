package com.xiaomi.sheng.extdisplay;

import android.app.Application;
import android.content.ComponentName;
import android.content.res.Configuration;
import android.hardware.display.DisplayManager;
import android.os.Handler;
import android.os.Looper;
import android.service.quicksettings.TileService;

public class ExtDisplayApp extends Application {
    private final Handler mMainHandler = new Handler(Looper.getMainLooper());

    private final DisplayManager.DisplayListener mDisplayListener =
            new DisplayManager.DisplayListener() {
                @Override
                public void onDisplayAdded(int displayId) {
                    ExtDisplaySummaryProvider.notifyChanged(ExtDisplayApp.this);
                    TileService.requestListeningState(
                            ExtDisplayApp.this,
                            new ComponentName(ExtDisplayApp.this, ExtDisplayTileService.class));
                }

                @Override
                public void onDisplayRemoved(int displayId) {
                    ExtOsdManager.get(ExtDisplayApp.this).onDisplayRemoved(displayId);
                    // Strictly cancel notification immediately if no external display remains
                    StateStore.DisplayState st = StateStore.readState(ExtDisplayApp.this);
                    if (!st.connected) {
                        StateReceiver.cancelNotification(ExtDisplayApp.this);
                    }
                    ExtDisplaySummaryProvider.notifyChanged(ExtDisplayApp.this);
                    TileService.requestListeningState(
                            ExtDisplayApp.this,
                            new ComponentName(ExtDisplayApp.this, ExtDisplayTileService.class));
                }

                @Override
                public void onDisplayChanged(int displayId) {
                    ExtDisplaySummaryProvider.notifyChanged(ExtDisplayApp.this);
                }
            };

    @Override
    public void onCreate() {
        super.onCreate();
        // Never post a notification on cold start; immediately scrub stale notification if disconnected
        if (!StateStore.readState(this).connected) {
            StateReceiver.cancelNotification(this);
        }
        DisplayManager dm = getSystemService(DisplayManager.class);
        if (dm != null) {
            dm.registerDisplayListener(mDisplayListener, mMainHandler);
        }
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        ExtOsdManager.get(this).onConfigurationChanged();
    }
}
