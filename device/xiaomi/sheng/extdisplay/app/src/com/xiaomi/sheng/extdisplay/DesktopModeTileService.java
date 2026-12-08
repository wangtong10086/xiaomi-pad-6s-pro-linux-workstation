package com.xiaomi.sheng.extdisplay;

import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;

/**
 * Dedicated one-tap Quick Settings tile ("桌面窗口") for toggling Android 16 Desktop Windowing
 * on Display 0 without reboot. Bidirectionally synced with sheng_extdisplay_helper via
 * desktop_state + ACTION_DESKTOP_MODE_CHANGED.
 */
public class DesktopModeTileService extends TileService {

    @Override
    public void onStartListening() {
        super.onStartListening();
        updateTileFromState();
    }

    @Override
    public void onTileAdded() {
        super.onTileAdded();
        updateTileFromState();
    }

    @Override
    public void onClick() {
        super.onClick();
        StateStore.DisplayState st = StateStore.readState(this);
        boolean nextEnabled = !st.desktopWindowing;

        // Optimistic immediate visual feedback in QS shade
        Tile tile = getQsTile();
        if (tile != null) {
            tile.setLabel(getString(R.string.desktop_tile_label));
            tile.setState(nextEnabled ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
            tile.setSubtitle(nextEnabled ? "已开启" : "已关闭");
            tile.updateTile();
        }

        StateStore.writeDesktopWindowingFastAsync(this, nextEnabled, "tile");
    }

    private void updateTileFromState() {
        Tile tile = getQsTile();
        if (tile == null) return;

        StateStore.DisplayState st = StateStore.readState(this);
        tile.setLabel(getString(R.string.desktop_tile_label));
        tile.setState(st.desktopWindowing ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
        tile.setSubtitle(StateStore.desktopTileSubtitle(st));
        tile.updateTile();
    }
}
