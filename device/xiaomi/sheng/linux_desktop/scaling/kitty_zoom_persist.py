"""Kitty 0.41.1 watcher to persist user font-size zoom changes across restarts."""

from __future__ import annotations

import math
import os
import tempfile
from typing import Any

try:
    from kitty.fast_data_types import os_window_font_size
except ImportError:
    os_window_font_size = None

_MIN_FONT_SIZE = 4.0
_MAX_FONT_SIZE = 120.0
_EPSILON = 0.05

_last_seen_by_os_win: dict[int, float] = {}
_last_written_size: float | None = None


def _kitty_config_dir() -> str:
    kitty_cfg = os.environ.get("KITTY_CONFIG_DIRECTORY")
    if kitty_cfg:
        return os.path.expanduser(kitty_cfg)
    xdg_cfg = os.environ.get("XDG_CONFIG_HOME")
    base_cfg = os.path.expanduser(xdg_cfg) if xdg_cfg else os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base_cfg, "kitty")


def _saved_font_conf_path() -> str:
    return os.path.join(_kitty_config_dir(), "saved-font-size.conf")


def _read_font_size(os_window_id: int) -> float | None:
    if os_window_font_size is None:
        return None
    sz = os_window_font_size(os_window_id)
    if isinstance(sz, bool) or not isinstance(sz, (int, float)):
        return None
    sz_f = float(sz)
    if not math.isfinite(sz_f) or sz_f < _MIN_FONT_SIZE or sz_f > _MAX_FONT_SIZE:
        return None
    return sz_f


def _write_saved_font_size(sz: float) -> None:
    global _last_written_size
    target_path = _saved_font_conf_path()
    target_dir = os.path.dirname(target_path)
    os.makedirs(target_dir, mode=0o755, exist_ok=True)
    if _last_written_size is not None and abs(sz - _last_written_size) < _EPSILON and os.path.exists(target_path):
        return
    content = f"font_size {sz:.1f}\n"
    fd, tmp_path = tempfile.mkstemp(prefix=".saved-font-size.", suffix=".tmp", dir=target_dir)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(content)
            f.flush()
        os.chmod(tmp_path, 0o644)
        os.replace(tmp_path, target_path)
    except Exception:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise
    _last_written_size = sz


def _maybe_persist_font_size(window: Any) -> None:
    wid = getattr(window, "os_window_id", None)
    if not isinstance(wid, int):
        return
    sz = _read_font_size(wid)
    if sz is None:
        return
    prev = _last_seen_by_os_win.get(wid)
    if prev is None:
        _last_seen_by_os_win[wid] = sz
        return
    if abs(sz - prev) >= _EPSILON:
        _last_seen_by_os_win[wid] = sz
        _write_saved_font_size(sz)


def on_resize(boss: Any, window: Any, data: dict[str, Any]) -> None:
    try:
        _maybe_persist_font_size(window)
    except Exception:
        pass


def on_focus_change(boss: Any, window: Any, data: dict[str, Any]) -> None:
    try:
        _maybe_persist_font_size(window)
    except Exception:
        pass


def on_close(boss: Any, window: Any, data: dict[str, Any]) -> None:
    try:
        _maybe_persist_font_size(window)
        wid = getattr(window, "os_window_id", None)
        if isinstance(wid, int) and wid in _last_seen_by_os_win:
            other_open = False
            if boss is not None and hasattr(boss, "all_windows"):
                cur_id = getattr(window, "id", None)
                for other in boss.all_windows:
                    if getattr(other, "os_window_id", None) == wid and getattr(other, "id", None) != cur_id:
                        other_open = True
                        break
            if not other_open:
                _last_seen_by_os_win.pop(wid, None)
    except Exception:
        pass
