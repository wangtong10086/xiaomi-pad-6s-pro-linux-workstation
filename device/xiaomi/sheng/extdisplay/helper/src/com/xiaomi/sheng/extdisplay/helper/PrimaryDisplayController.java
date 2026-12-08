package com.xiaomi.sheng.extdisplay.helper;

import android.app.ActivityTaskManager;
import android.app.IActivityTaskManager;
import android.hardware.display.DisplayTopology;
import android.hardware.display.IDisplayManager;
import android.util.Log;
import android.view.Display;

import java.util.Map;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;

/**
 * Controls Android 16 DisplayTopology primary display selection in Extend mode,
 * keeping display relative positions intact and aligning top focus so newly launched
 * apps and pointer/shade follow the chosen primary display.
 */
public final class PrimaryDisplayController {
    private static final String TAG = "ShengExtPrimary";

    private final ScheduledExecutorService mScheduler;
    private ScheduledFuture<?> mPendingFocusRetry;

    public PrimaryDisplayController(ScheduledExecutorService scheduler) {
        mScheduler = scheduler;
    }

    public synchronized int getLivePrimaryDisplayId(IDisplayManager dm) {
        if (dm == null) {
            return Display.DEFAULT_DISPLAY;
        }
        try {
            DisplayTopology topo = dm.getDisplayTopology();
            if (topo != null && !topo.isEmpty()) {
                int pid = topo.getPrimaryDisplayId();
                if (pid >= 0) {
                    return pid;
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed reading DisplayTopology", t);
        }
        return Display.DEFAULT_DISPLAY;
    }

    /**
     * Applies desired primary display preference.
     *
     * @param dm          IDisplayManager binder
     * @param primaryPref "internal" or "external"
     * @param mode        "extend" | "mirror" | "external_only" | "disabled"
     * @param extId       Logical external display ID (or <= 0 if disconnected)
     * @param connected   Whether external display is currently connected
     * @param moveFocus   Whether to align WM focus to the target primary display
     * @return Live DisplayTopology mPrimaryDisplayId after applying
     */
    public synchronized int applyPrimary(
            IDisplayManager dm,
            String primaryPref,
            String mode,
            int extId,
            boolean connected,
            boolean moveFocus) {
        cancelPendingFocusRetryLocked();

        if (dm == null) {
            return Display.DEFAULT_DISPLAY;
        }

        // Primary switching is only active in extend mode when an external display is connected.
        int targetId = Display.DEFAULT_DISPLAY;
        if (connected && "extend".equals(mode) && "external".equals(primaryPref) && extId > 0) {
            targetId = extId;
        }

        try {
            DisplayTopology topo = dm.getDisplayTopology();
            if (topo == null || topo.isEmpty() || topo.getRoot() == null) {
                Log.i(TAG, "DisplayTopology empty; primary remains " + Display.DEFAULT_DISPLAY);
                return Display.DEFAULT_DISPLAY;
            }

            Map<Integer, DisplayTopology.TreeNode> nodes = topo.allNodesIdMap();
            if (!nodes.containsKey(targetId)) {
                Log.w(TAG, "Target primary display " + targetId + " not in topology nodes "
                        + nodes.keySet() + "; falling back to 0");
                targetId = nodes.containsKey(Display.DEFAULT_DISPLAY)
                        ? Display.DEFAULT_DISPLAY
                        : topo.getPrimaryDisplayId();
            }

            if (topo.getPrimaryDisplayId() != targetId) {
                DisplayTopology.TreeNode rootCopy = topo.getRoot().copy();
                DisplayTopology updated = new DisplayTopology(rootCopy, targetId);
                dm.setDisplayTopology(updated);
                Log.i(TAG, "Updated DisplayTopology mPrimaryDisplayId: "
                        + topo.getPrimaryDisplayId() + " -> " + targetId
                        + " (pref=" + primaryPref + ", mode=" + mode + ")");
            }

            int livePrimary = getLivePrimaryDisplayId(dm);
            if (moveFocus && connected && "extend".equals(mode) && livePrimary == targetId) {
                focusDisplaySafe(targetId);
                // Re-apply once after 250ms in case a tap release on the switcher UI (on the
                // other display) momentarily reclaimed top focus right after writing cmd.
                final int retryTarget = targetId;
                mPendingFocusRetry = mScheduler.schedule(() -> {
                    try {
                        if (getLivePrimaryDisplayId(dm) == retryTarget) {
                            focusDisplaySafe(retryTarget);
                        }
                    } catch (Throwable ignored) {
                    }
                }, 250L, TimeUnit.MILLISECONDS);
            }
            return livePrimary;
        } catch (Throwable t) {
            Log.e(TAG, "Failed setting DisplayTopology primary=" + targetId, t);
            return getLivePrimaryDisplayId(dm);
        }
    }

    public synchronized void resetToDefault(IDisplayManager dm) {
        cancelPendingFocusRetryLocked();
        if (dm == null) {
            return;
        }
        try {
            DisplayTopology topo = dm.getDisplayTopology();
            if (topo == null || topo.isEmpty() || topo.getRoot() == null) {
                return;
            }
            if (topo.getPrimaryDisplayId() != Display.DEFAULT_DISPLAY
                    && topo.allNodesIdMap().containsKey(Display.DEFAULT_DISPLAY)) {
                DisplayTopology updated = new DisplayTopology(
                        topo.getRoot().copy(), Display.DEFAULT_DISPLAY);
                dm.setDisplayTopology(updated);
                Log.i(TAG, "Reset DisplayTopology mPrimaryDisplayId -> 0");
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed resetting DisplayTopology primary to 0", t);
        }
    }

    private void cancelPendingFocusRetryLocked() {
        if (mPendingFocusRetry != null) {
            mPendingFocusRetry.cancel(false);
            mPendingFocusRetry = null;
        }
    }

    private static void focusDisplaySafe(int displayId) {
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                atm.focusTopTask(displayId);
                Log.i(TAG, "Aligned WM focusTopTask(" + displayId + ")");
            }
        } catch (Throwable t) {
            Log.w(TAG, "focusTopTask(" + displayId + ") failed", t);
        }
    }
}
