package com.xiaomi.sheng.extdisplay;

import android.app.PendingIntent;
import android.content.Intent;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

public class ExtDisplayTileService extends TileService {

    @Override
    public void onStartListening() {
        super.onStartListening();
        updateTile();
    }

    @Override
    public void onTileAdded() {
        super.onTileAdded();
        updateTile();
    }

    @Override
    public void onClick() {
        super.onClick();
        Intent intent = new Intent(this, MainActivity.class);
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        PendingIntent pi = PendingIntent.getActivity(
                this,
                1001,
                intent,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        startActivityAndCollapse(pi);
    }

    private void updateTile() {
        Tile tile = getQsTile();
        if (tile == null) return;

        StateStore.DisplayState st = StateStore.readState(this);
        tile.setLabel("外接显示");

        if (!st.connected) {
            StateReceiver.cancelNotification(this);
            tile.setState(Tile.STATE_INACTIVE);
            tile.setSubtitle("未连接");
        } else if (StateStore.MODE_DISABLED.equals(st.mode)) {
            tile.setState(Tile.STATE_INACTIVE);
            tile.setSubtitle("不使用");
        } else {
            tile.setState(Tile.STATE_ACTIVE);
            if (StateStore.isExternalPrimaryEffective(st)) {
                tile.setSubtitle("拓展 · 外接主屏");
            } else {
                String hz = StateStore.monitorHz(st);
                tile.setSubtitle(hz.isEmpty()
                        ? StateStore.modeLabel(st.mode)
                        : (StateStore.modeLabel(st.mode) + " · " + hz + "Hz"));
            }
        }
        tile.updateTile();
    }
}
