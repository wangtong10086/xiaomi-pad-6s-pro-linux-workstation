#!/usr/bin/env python3
"""
System D-Bus bridges for Debian 13 desktop on Xiaomi Pad 6S Pro (sheng).

Exposes on the Debian system bus (/run/dbus/system_bus_socket):
  - org.freedesktop.NetworkManager (bridged to Android WifiController via sysctrl.sock)
  - org.bluez (bridged to Android BluetoothController via sysctrl.sock)
  - org.freedesktop.locale1
  - org.freedesktop.hostname1
  - org.freedesktop.timedate1
"""

from __future__ import annotations

import argparse
from collections import deque
from concurrent.futures import ThreadPoolExecutor
import ctypes
from dataclasses import dataclass, field
import errno
import json
import logging
import os
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from typing import Any, Callable
import uuid

import gi

gi.require_version("Gio", "2.0")
gi.require_version("GLib", "2.0")
from gi.repository import Gio, GLib  # noqa: E402


LOG = logging.getLogger("sheng-dbus-bridge")
DEFAULT_SYSCTRL_SOCK = "/run/sheng-hwc/sysctrl.sock"
UUID_NS = uuid.UUID("8e5b98e2-4a2b-47dc-b71e-34b5c2d9a100")

NM_PATH = "/org/freedesktop/NetworkManager"
NM_OM_PATH = "/org/freedesktop"
NM_SETTINGS_PATH = "/org/freedesktop/NetworkManager/Settings"
NM_AGENT_MGR_PATH = "/org/freedesktop/NetworkManager/AgentManager"
NM_DEV_PATH = "/org/freedesktop/NetworkManager/Devices/1"
NM_AC_PATH = "/org/freedesktop/NetworkManager/ActiveConnection/1"
NM_IP4_PATH = "/org/freedesktop/NetworkManager/IP4Config/1"
NM_DHCP4_PATH = "/org/freedesktop/NetworkManager/DHCP4Config/1"
NM_IP6_PATH = "/org/freedesktop/NetworkManager/IP6Config/1"

BLUEZ_ROOT = "/org/bluez"
BLUEZ_ADAPTER_PATH = "/org/bluez/hci0"

RFKILL_DEV_PATH = "/dev/rfkill"
RFKILL_TYPE_ALL = 0
RFKILL_TYPE_BLUETOOTH = 2
RFKILL_OP_ADD = 0
RFKILL_OP_CHANGE = 2
RFKILL_OP_CHANGE_ALL = 3

# Linux FUSE ABI constants (protocol 7.31 on aarch64/generic)
_FUSE_LOOKUP = 1
_FUSE_FORGET = 2
_FUSE_GETATTR = 3
_FUSE_SETATTR = 4
_FUSE_OPEN = 14
_FUSE_READ = 15
_FUSE_WRITE = 16
_FUSE_RELEASE = 18
_FUSE_GETXATTR = 22
_FUSE_LISTXATTR = 23
_FUSE_FLUSH = 25
_FUSE_INIT = 26
_FUSE_INTERRUPT = 31
_FUSE_ACCESS = 34
_FUSE_IOCTL = 39
_FUSE_POLL = 40
_FUSE_BATCH_FORGET = 42
_FUSE_LSEEK = 46
_FUSE_NOTIFY_POLL = 1
_FOPEN_DIRECT_IO = 1 << 0
_FOPEN_NONSEEKABLE = 1 << 3
_FUSE_POLL_SCHEDULE_NOTIFY = 1 << 0
_MS_NOSUID = 2
_MS_NODEV = 4
_MS_SLAVE = 1 << 19
_MNT_DETACH = 2


def _var(sig: str, val: Any) -> GLib.Variant:
    return GLib.Variant(sig, val)


def _props_to_variants(props: dict[str, tuple[str, Any]]) -> dict[str, GLib.Variant]:
    return {k: GLib.Variant(sig, val) for k, (sig, val) in props.items()}


def _unpack_variant_dict(v: Any) -> Any:
    if isinstance(v, GLib.Variant):
        return v.unpack()
    return v


def _ip4_to_u32(ip_str: str) -> int:
    try:
        return struct.unpack("=I", socket.inet_aton(ip_str))[0]
    except OSError:
        return 0


def _ip6_to_bytes(ip_str: str) -> bytes:
    try:
        return socket.inet_pton(socket.AF_INET6, ip_str.split("%", 1)[0])
    except OSError:
        return b""


def _ssid_bytes_from_hex(ssid_hex: str, fallback_ssid: str = "") -> bytes:
    if ssid_hex:
        try:
            return bytes.fromhex(ssid_hex)
        except ValueError:
            pass
    return (fallback_ssid or "").encode("utf-8", errors="replace")


def _ssid_str_from_bytes(raw: bytes) -> str:
    return raw.decode("utf-8", errors="replace")


def _rssi_to_strength(rssi: int) -> int:
    if rssi <= -100:
        return 0
    if rssi >= -50:
        return 100
    return max(0, min(100, 2 * (rssi + 100)))


def _rfkill_event(op: int, soft: bool) -> bytes:
    """Pack an 8-byte Linux struct rfkill_event for virtual Bluetooth idx 0."""
    return struct.pack("<IBBBB", 0, RFKILL_TYPE_BLUETOOTH, op, 1 if soft else 0, 0)


class VirtualRfkillFuse:
    """
    Virtual per-open-fd /dev/rfkill implemented via single-file Linux FUSE.

    QTI's Android BT HAL controls GPIO 382 directly, leaving /dev/rfkill 0600
    and kernel rfkill0 unwriteable. Mounting a 0666 FUSE node over /dev/rfkill
    inside the Debian chroot lets BluezQt (kded6, kcm_bluetooth, plasmashell)
    open, read, poll, and toggle Bluetooth rfkill cleanly as user droid without
    touching Android's /dev/rfkill or weakening SELinux.
    """

    def __init__(
        self,
        on_write_blocked: Callable[[bool], None],
        path: str = RFKILL_DEV_PATH,
        initial_soft: bool = False,
    ):
        self._path = path
        self._on_write_blocked = on_write_blocked
        self._soft = bool(initial_soft)
        self._lock = threading.Lock()
        self._fhs: dict[int, dict[str, Any]] = {}
        self._next_fh = 1
        self._fuse_fd = -1
        self._stop_rfd = -1
        self._stop_wfd = -1
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._libc = ctypes.CDLL("libc.so.6", use_errno=True)
        self._libc.mount.argtypes = [
            ctypes.c_char_p,
            ctypes.c_char_p,
            ctypes.c_char_p,
            ctypes.c_ulong,
            ctypes.c_char_p,
        ]
        self._libc.mount.restype = ctypes.c_int
        self._libc.umount2.argtypes = [ctypes.c_char_p, ctypes.c_int]
        self._libc.umount2.restype = ctypes.c_int

    def start(self) -> None:
        if self._thread is not None:
            return
        self._isolate_parent_slave()
        self._cleanup_stale_mounts()
        self._ensure_mountpoint_exists()
        fuse_fd = os.open("/dev/fuse", os.O_RDWR | os.O_CLOEXEC)
        opts = f"fd={fuse_fd},rootmode=100666,user_id=0,group_id=0,allow_other".encode("utf-8")
        rc = self._libc.mount(
            b"sheng_rfkill",
            self._path.encode("utf-8"),
            b"fuse",
            _MS_NOSUID | _MS_NODEV,
            opts,
        )
        if rc != 0:
            err = ctypes.get_errno()
            os.close(fuse_fd)
            raise OSError(err, f"mount fuse on {self._path} failed: {os.strerror(err)}")
        self._fuse_fd = fuse_fd
        rfd, wfd = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)
        self._stop_rfd = rfd
        self._stop_wfd = wfd
        self._stop.clear()
        self._thread = threading.Thread(target=self._serve_loop, name="rfkill-fuse", daemon=True)
        self._thread.start()
        LOG.info("Mounted virtual FUSE rfkill at %s (soft=%s)", self._path, self._soft)

    def stop(self) -> None:
        self._stop.set()
        wfd = self._stop_wfd
        if wfd >= 0:
            try:
                os.write(wfd, b"\x01")
            except OSError:
                pass
        fd = self._fuse_fd
        self._fuse_fd = -1
        if fd >= 0:
            try:
                os.close(fd)
            except OSError:
                pass
        if self._thread is not None:
            self._thread.join(timeout=1.5)
            self._thread = None
        for pfd_attr in ("_stop_rfd", "_stop_wfd"):
            pfd = getattr(self, pfd_attr, -1)
            setattr(self, pfd_attr, -1)
            if pfd >= 0:
                try:
                    os.close(pfd)
                except OSError:
                    pass
        self._cleanup_stale_mounts()

    def set_soft(self, soft: bool) -> None:
        soft_b = bool(soft)
        notify_khs: list[int] = []
        blocked_reads: list[tuple[int, bytes]] = []
        ev: bytes | None = None
        with self._lock:
            if soft_b == self._soft:
                return
            self._soft = soft_b
            ev = _rfkill_event(RFKILL_OP_CHANGE, soft_b)
            for st in self._fhs.values():
                if not st["readable"]:
                    continue
                waiters: list[tuple[int, int]] = st["waiters"]
                if waiters:
                    req_unique, size = waiters.pop(0)
                    blocked_reads.append((req_unique, ev[:size]))
                    continue
                st["q"].append(ev)
                kh = st.get("kh")
                if kh is not None:
                    st["kh"] = None
                    notify_khs.append(kh)
        for req_unique, data in blocked_reads:
            self._write_fuse_reply(req_unique, 0, data)
        for kh in notify_khs:
            self._write_fuse_raw(struct.pack("<IiQ", 24, _FUSE_NOTIFY_POLL, 0) + struct.pack("<Q", kh))

    def _cleanup_stale_mounts(self) -> None:
        path_b = self._path.encode("utf-8")
        for _ in range(4):
            if self._libc.umount2(path_b, _MNT_DETACH) != 0:
                break

    def _isolate_parent_slave(self) -> None:
        parent = (os.path.dirname(self._path) or "/").encode("utf-8")
        if self._libc.mount(b"", parent, b"", _MS_SLAVE, b"") != 0:
            err = ctypes.get_errno()
            raise OSError(err, f"mount MS_SLAVE on {parent.decode()} failed: {os.strerror(err)}")

    def _ensure_mountpoint_exists(self) -> None:
        try:
            os.lstat(self._path)
        except FileNotFoundError:
            fd = os.open(self._path, os.O_CREAT | os.O_WRONLY | os.O_CLOEXEC, 0o600)
            os.close(fd)

    def _write_fuse_raw(self, buf: bytes) -> None:
        fd = self._fuse_fd
        if fd < 0:
            return
        try:
            os.write(fd, buf)
        except OSError as exc:
            if exc.errno not in (errno.ENOENT, errno.EBADF, errno.ENODEV):
                LOG.debug("FUSE write error: %s", exc)

    def _write_fuse_reply(self, unique: int, err: int, body: bytes = b"") -> None:
        hdr = struct.pack("<IiQ", 16 + len(body), err, unique)
        self._write_fuse_raw(hdr + body)

    def _attr_body(self) -> bytes:
        attr = struct.pack(
            "<QQQQQQIIIIIIIIII",
            1, 0, 0, 0, 0, 0, 0, 0, 0, 0o100666, 1, 0, 0, 0, 4096, 0,
        )
        return struct.pack("<QII", 0, 0, 0) + attr

    def _serve_loop(self) -> None:
        while not self._stop.is_set():
            fd = self._fuse_fd
            stop_rfd = self._stop_rfd
            if fd < 0:
                break
            watch = [fd, stop_rfd] if stop_rfd >= 0 else [fd]
            try:
                r, _, _ = select.select(watch, [], [], None)
            except (OSError, ValueError):
                break
            if stop_rfd >= 0 and stop_rfd in r:
                break
            if fd not in r:
                continue
            try:
                req = os.read(fd, 65536)
            except OSError as exc:
                if exc.errno in (errno.EINTR, errno.EAGAIN):
                    continue
                break
            if len(req) < 40:
                continue
            _rlen, opcode, unique, _nodeid, _uid, _gid, _pid, _pad = struct.unpack("<IIQQIIII", req[:40])
            payload = req[40:]
            try:
                self._handle_request(opcode, unique, payload)
            except Exception as exc:
                LOG.debug("Unhandled FUSE op %s error: %s", opcode, exc)
                if opcode not in (_FUSE_FORGET, _FUSE_BATCH_FORGET, _FUSE_INTERRUPT):
                    self._write_fuse_reply(unique, -errno.EIO)

    def _handle_request(self, opcode: int, unique: int, payload: bytes) -> None:
        if opcode in (_FUSE_FORGET, _FUSE_BATCH_FORGET):
            return
        if opcode == _FUSE_INTERRUPT:
            target_unique = struct.unpack("<Q", payload[:8])[0]
            cancelled = False
            with self._lock:
                for st in self._fhs.values():
                    waiters: list[tuple[int, int]] = st["waiters"]
                    for idx, (wu, _sz) in enumerate(waiters):
                        if wu == target_unique:
                            waiters.pop(idx)
                            cancelled = True
                            break
                    if cancelled:
                        break
            if cancelled:
                self._write_fuse_reply(target_unique, -errno.EINTR)
            return
        if opcode == _FUSE_INIT:
            body = struct.pack("<IIIIHHIIHH7I", 7, 31, 0, 0, 1, 1, 4096, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0)
            self._write_fuse_reply(unique, 0, body)
            return
        if opcode in (_FUSE_GETATTR, _FUSE_SETATTR):
            self._write_fuse_reply(unique, 0, self._attr_body())
            return
        if opcode == _FUSE_ACCESS:
            self._write_fuse_reply(unique, 0)
            return
        if opcode == _FUSE_OPEN:
            flags = struct.unpack("<II", payload[:8])[0]
            readable = (flags & os.O_ACCMODE) != os.O_WRONLY
            with self._lock:
                fh = self._next_fh
                self._next_fh += 1
                q: deque[bytes] = deque()
                if readable:
                    q.append(_rfkill_event(RFKILL_OP_ADD, self._soft))
                self._fhs[fh] = {"readable": readable, "q": q, "kh": None, "waiters": []}
            body = struct.pack("<QII", fh, _FOPEN_DIRECT_IO | _FOPEN_NONSEEKABLE, 0)
            self._write_fuse_reply(unique, 0, body)
            return
        if opcode == _FUSE_READ:
            fh, _off, size, _read_flags, _lock_owner, flags, _ = struct.unpack("<QQIIQII", payload[:40])
            if size < 8:
                self._write_fuse_reply(unique, -errno.EINVAL)
                return
            with self._lock:
                st = self._fhs.get(fh)
                if st is None or not st["readable"]:
                    self._write_fuse_reply(unique, -errno.EBADF)
                    return
                if st["q"]:
                    chunk = st["q"].popleft()
                    self._write_fuse_reply(unique, 0, chunk[:size])
                elif flags & os.O_NONBLOCK:
                    self._write_fuse_reply(unique, -errno.EAGAIN)
                else:
                    st["waiters"].append((unique, size))
            return
        if opcode == _FUSE_WRITE:
            fh, _off, size, _write_flags, _lock_owner, _flags, _ = struct.unpack("<QQIIQII", payload[:40])
            wdata = payload[40 : 40 + size]
            if len(wdata) < 8:
                self._write_fuse_reply(unique, -errno.EINVAL)
                return
            idx, typ, op, soft, _hard = struct.unpack("<IBBBB", wdata[:8])
            self._write_fuse_reply(unique, 0, struct.pack("<II", len(wdata), 0))
            if typ in (RFKILL_TYPE_ALL, RFKILL_TYPE_BLUETOOTH) and (
                op == RFKILL_OP_CHANGE_ALL or (op == RFKILL_OP_CHANGE and idx == 0)
            ):
                blocked = bool(soft != 0)
                self.set_soft(blocked)
                self._on_write_blocked(blocked)
            return
        if opcode == _FUSE_POLL:
            fh, kh, pflags, events = struct.unpack("<QQII", payload[:24])
            with self._lock:
                st = self._fhs.get(fh)
                has_data = bool(st and st["q"])
                if not has_data and (pflags & _FUSE_POLL_SCHEDULE_NOTIFY) and st is not None:
                    st["kh"] = kh
                rev = (events & (select.EPOLLIN | select.EPOLLRDNORM)) if has_data else 0
                # Reply under _lock so FUSE_NOTIFY_POLL never races ahead of FUSE_POLL reply.
                self._write_fuse_reply(unique, 0, struct.pack("<II", rev, 0))
            return
        if opcode == _FUSE_FLUSH:
            fh = struct.unpack("<Q", payload[:8])[0]
            cancelled_waiters: list[int] = []
            with self._lock:
                st = self._fhs.get(fh)
                if st is not None and st["waiters"]:
                    cancelled_waiters = [wu for wu, _sz in st["waiters"]]
                    st["waiters"].clear()
            for wu in cancelled_waiters:
                self._write_fuse_reply(wu, -errno.EINTR)
            self._write_fuse_reply(unique, 0)
            return
        if opcode == _FUSE_RELEASE:
            fh = struct.unpack("<Q", payload[:8])[0]
            cancelled_waiters = []
            with self._lock:
                st = self._fhs.pop(fh, None)
                if st is not None and st["waiters"]:
                    cancelled_waiters = [wu for wu, _sz in st["waiters"]]
            for wu in cancelled_waiters:
                self._write_fuse_reply(wu, -errno.EBADF)
            self._write_fuse_reply(unique, 0)
            return
        if opcode == _FUSE_LSEEK:
            self._write_fuse_reply(unique, -errno.ESPIPE)
            return
        if opcode == _FUSE_IOCTL:
            self._write_fuse_reply(unique, -errno.ENOTTY)
            return
        if opcode in (_FUSE_LOOKUP,):
            self._write_fuse_reply(unique, -errno.ENOENT)
            return
        self._write_fuse_reply(unique, -errno.ENOSYS)


def _err_dbus(name: str, msg: str) -> GLib.Error:
    return GLib.Error.new_literal(Gio.DBusError.quark(), f"{name}: {msg}", Gio.DBusError.FAILED)


# ---------------------------------------------------------------------------
# Async / Reconnecting SysCtrl AF_UNIX JSON-RPC Client
# ---------------------------------------------------------------------------


class SysCtrlClient:
    """Thread-safe newline-delimited JSON-RPC client for sheng_sysctrl_helper."""

    def __init__(self, sock_path: str, on_event: Callable[[str], None], on_connect: Callable[[], None]):
        self.sock_path = sock_path
        self.on_event = on_event
        self.on_connect = on_connect
        self._lock = threading.Lock()
        self._write_lock = threading.Lock()
        self._sock: socket.socket | None = None
        self._next_id = 1
        self._pending: dict[int, tuple[threading.Event, dict[str, Any]]] = {}
        self._stop = False
        self._thread = threading.Thread(target=self._io_loop, name="sysctrl-io", daemon=True)

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._stop = True
        with self._lock:
            if self._sock is not None:
                try:
                    self._sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                try:
                    self._sock.close()
                except OSError:
                    pass
                self._sock = None

    def _close_sock(self, sock: socket.socket | None) -> None:
        with self._lock:
            if self._sock is sock and sock is not None:
                self._sock = None
            for req_id, (ev, box) in list(self._pending.items()):
                box["error"] = "sysctrl socket disconnected"
                box["ok"] = False
                ev.set()
            self._pending.clear()
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass

    def _io_loop(self) -> None:
        backoff = 0.5
        while not self._stop:
            sock: socket.socket | None = None
            try:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                sock.settimeout(5.0)
                sock.connect(self.sock_path)
                sock.settimeout(None)
                with self._lock:
                    self._sock = sock
                backoff = 0.5
                LOG.info("Connected to sysctrl socket %s", self.sock_path)
                try:
                    self.on_connect()
                except Exception:
                    LOG.exception("on_connect callback failed")

                with sock.makefile("r", encoding="utf-8", errors="replace") as reader:
                    for raw_line in reader:
                        if self._stop:
                            break
                        line = raw_line.strip()
                        if not line:
                            continue
                        try:
                            msg = json.loads(line)
                        except json.JSONDecodeError:
                            LOG.warning("Invalid JSON from sysctrl: %s", line[:200])
                            continue
                        if "id" in msg and msg["id"] is not None:
                            req_id = msg["id"]
                            with self._lock:
                                entry = self._pending.pop(req_id, None)
                            if entry is not None:
                                ev, box = entry
                                box.update(msg)
                                ev.set()
                        elif "event" in msg:
                            ev_name = str(msg["event"])
                            try:
                                self.on_event(ev_name)
                            except Exception:
                                LOG.exception("on_event(%s) failed", ev_name)
            except OSError as exc:
                LOG.debug("sysctrl connection loop: %s", exc)
            finally:
                self._close_sock(sock)
            if not self._stop:
                time.sleep(backoff)
                backoff = min(3.0, backoff * 1.5)

    def call(self, method: str, params: dict[str, Any] | None = None, timeout: float = 15.0) -> dict[str, Any]:
        ev = threading.Event()
        box: dict[str, Any] = {}
        with self._lock:
            sock = self._sock
            if sock is None:
                raise RuntimeError("sysctrl helper not connected")
            req_id = self._next_id
            self._next_id += 1
            self._pending[req_id] = (ev, box)

        payload = json.dumps({"id": req_id, "method": method, "params": params or {}}, separators=(",", ":")) + "\n"
        try:
            with self._write_lock:
                sock.sendall(payload.encode("utf-8"))
        except OSError as exc:
            with self._lock:
                self._pending.pop(req_id, None)
            raise RuntimeError(f"sysctrl write failed: {exc}") from exc

        if not ev.wait(timeout):
            with self._lock:
                self._pending.pop(req_id, None)
            raise TimeoutError(f"sysctrl RPC '{method}' timed out after {timeout}s")

        if not box.get("ok", False):
            err = box.get("error") or box.get("result", {}).get("error") or f"RPC '{method}' failed"
            raise RuntimeError(str(err))
        result = box.get("result")
        return result if isinstance(result, dict) else {"value": result}


# ---------------------------------------------------------------------------
# Base D-Bus Service Wrapper (Gio.DBusConnection + GLib.MainLoop)
# ---------------------------------------------------------------------------


@dataclass
class _RegisteredObject:
    path: str
    interfaces: dict[str, dict[str, tuple[str, Any]]]  # iface -> {prop: (sig, val)}
    reg_ids: list[int] = field(default_factory=list)


class DBusServiceBase:
    """Dedicated D-Bus connection + ObjectManager + typed property tracking."""

    def __init__(self, bus_name: str, xml_text: str, om_path: str | None = None):
        self.bus_name = bus_name
        self.om_path = om_path
        self.node_info = Gio.DBusNodeInfo.new_for_xml(xml_text)
        self.iface_map = {iface.name: iface for iface in self.node_info.interfaces}
        self.conn: Gio.DBusConnection | None = None
        self.own_id = 0
        self.objects: dict[str, _RegisteredObject] = {}
        self.method_handlers: dict[tuple[str, str], Callable[..., Any]] = {}
        self.set_handlers: dict[tuple[str, str], Callable[[str, str, str, GLib.Variant], bool]] = {}
        self.dynamic_getters: dict[tuple[str, str], Callable[[str, str, str], GLib.Variant]] = {}

    def connect(self) -> None:
        addr = os.environ.get("DBUS_SYSTEM_BUS_ADDRESS")
        if not addr:
            addr = Gio.dbus_address_get_for_bus_sync(Gio.BusType.SYSTEM, None)
        flags = (
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT
            | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION
        )
        self.conn = Gio.DBusConnection.new_for_address_sync(addr, flags, None, None)
        self.own_id = Gio.bus_own_name_on_connection(
            self.conn,
            self.bus_name,
            Gio.BusNameOwnerFlags.ALLOW_REPLACEMENT | Gio.BusNameOwnerFlags.REPLACE,
            self._on_name_acquired,
            self._on_name_lost,
        )

    def _on_name_acquired(self, _conn: Gio.DBusConnection, name: str) -> None:
        LOG.info("Owned system D-Bus name: %s", name)

    def _on_name_lost(self, _conn: Gio.DBusConnection, name: str) -> None:
        LOG.warning("Lost/failed system D-Bus name: %s", name)

    def register_object(
        self,
        path: str,
        iface_props: dict[str, dict[str, tuple[str, Any]]],
        emit_om_signal: bool = True,
    ) -> None:
        assert self.conn is not None
        if path in self.objects:
            self.update_object_interfaces(path, iface_props)
            return

        reg_ids: list[int] = []
        for iface_name in iface_props:
            iface_info = self.iface_map[iface_name]
            rid = self.conn.register_object(
                path,
                iface_info,
                self._on_method_call,
                self._on_get_property,
                self._on_set_property,
            )
            reg_ids.append(rid)

        stored = {iface: dict(props) for iface, props in iface_props.items()}
        self.objects[path] = _RegisteredObject(path=path, interfaces=stored, reg_ids=reg_ids)

        if emit_om_signal and self.om_path and path != self.om_path:
            payload = {iface: _props_to_variants(props) for iface, props in stored.items()}
            self.emit_signal(
                self.om_path,
                "org.freedesktop.DBus.ObjectManager",
                "InterfacesAdded",
                GLib.Variant("(oa{sa{sv}})", (path, payload)),
            )

    def update_object_interfaces(
        self,
        path: str,
        new_iface_props: dict[str, dict[str, tuple[str, Any]]],
    ) -> None:
        assert self.conn is not None
        obj = self.objects.get(path)
        if obj is None:
            self.register_object(path, new_iface_props, emit_om_signal=True)
            return

        # Add new interfaces dynamically if needed
        added_ifaces: dict[str, dict[str, GLib.Variant]] = {}
        for iface_name, props in new_iface_props.items():
            if iface_name not in obj.interfaces:
                iface_info = self.iface_map[iface_name]
                rid = self.conn.register_object(
                    path,
                    iface_info,
                    self._on_method_call,
                    self._on_get_property,
                    self._on_set_property,
                )
                obj.reg_ids.append(rid)
                obj.interfaces[iface_name] = dict(props)
                added_ifaces[iface_name] = _props_to_variants(props)
            else:
                self.set_props(path, iface_name, props)

        # Remove dropped interfaces if any (except ObjectManager itself)
        removed_ifaces = [iface for iface in list(obj.interfaces) if iface not in new_iface_props]
        if removed_ifaces and self.om_path and path != self.om_path:
            # Re-register remaining cleanly if interface disappeared (rare, e.g. Battery1)
            for rid in obj.reg_ids:
                self.conn.unregister_object(rid)
            obj.reg_ids.clear()
            for iface in removed_ifaces:
                del obj.interfaces[iface]
            for iface_name in list(obj.interfaces):
                rid = self.conn.register_object(
                    path,
                    self.iface_map[iface_name],
                    self._on_method_call,
                    self._on_get_property,
                    self._on_set_property,
                )
                obj.reg_ids.append(rid)
            self.emit_signal(
                self.om_path,
                "org.freedesktop.DBus.ObjectManager",
                "InterfacesRemoved",
                GLib.Variant("(oas)", (path, removed_ifaces)),
            )

        if added_ifaces and self.om_path and path != self.om_path:
            self.emit_signal(
                self.om_path,
                "org.freedesktop.DBus.ObjectManager",
                "InterfacesAdded",
                GLib.Variant("(oa{sa{sv}})", (path, added_ifaces)),
            )

    def unregister_object(self, path: str, emit_om_signal: bool = True) -> None:
        assert self.conn is not None
        obj = self.objects.pop(path, None)
        if obj is None:
            return
        removed = list(obj.interfaces.keys())
        for rid in obj.reg_ids:
            self.conn.unregister_object(rid)
        if emit_om_signal and self.om_path and path != self.om_path and removed:
            self.emit_signal(
                self.om_path,
                "org.freedesktop.DBus.ObjectManager",
                "InterfacesRemoved",
                GLib.Variant("(oas)", (path, removed)),
            )

    def set_props(self, path: str, iface_name: str, updates: dict[str, tuple[str, Any]]) -> None:
        obj = self.objects.get(path)
        if obj is None:
            return
        cur = obj.interfaces.setdefault(iface_name, {})
        changed: dict[str, GLib.Variant] = {}
        for k, (sig, val) in updates.items():
            old = cur.get(k)
            if old != (sig, val):
                cur[k] = (sig, val)
                changed[k] = GLib.Variant(sig, val)
        if changed:
            self.emit_signal(
                path,
                "org.freedesktop.DBus.Properties",
                "PropertiesChanged",
                GLib.Variant("(sa{sv}as)", (iface_name, changed, [])),
            )

    def get_prop_val(self, path: str, iface_name: str, prop: str, default: Any = None) -> Any:
        obj = self.objects.get(path)
        if obj is None:
            return default
        pair = obj.interfaces.get(iface_name, {}).get(prop)
        return pair[1] if pair else default

    def emit_signal(
        self,
        path: str,
        iface_name: str,
        signal_name: str,
        params: GLib.Variant | None = None,
        dest: str | None = None,
    ) -> None:
        if self.conn is None:
            return
        try:
            self.conn.emit_signal(dest, path, iface_name, signal_name, params)
        except Exception as exc:
            LOG.debug("emit_signal(%s, %s.%s) error: %s", path, iface_name, signal_name, exc)

    def get_managed_objects(self) -> dict[str, dict[str, dict[str, GLib.Variant]]]:
        managed: dict[str, dict[str, dict[str, GLib.Variant]]] = {}
        for path, obj in self.objects.items():
            if path == self.om_path:
                continue
            ifaces_dict: dict[str, dict[str, GLib.Variant]] = {}
            for iface_name, props in obj.interfaces.items():
                ifaces_dict[iface_name] = _props_to_variants(props)
            if ifaces_dict:
                managed[path] = ifaces_dict
        return managed

    def _on_get_property(
        self,
        _conn: Gio.DBusConnection,
        _sender: str,
        path: str,
        iface_name: str,
        prop_name: str,
    ) -> GLib.Variant | None:
        dyn = self.dynamic_getters.get((iface_name, prop_name))
        if dyn is not None:
            return dyn(path, iface_name, prop_name)
        obj = self.objects.get(path)
        if obj is None:
            return None
        pair = obj.interfaces.get(iface_name, {}).get(prop_name)
        if pair is None:
            return None
        return GLib.Variant(pair[0], pair[1])

    def _on_set_property(
        self,
        _conn: Gio.DBusConnection,
        _sender: str,
        path: str,
        iface_name: str,
        prop_name: str,
        value: GLib.Variant,
    ) -> bool:
        handler = self.set_handlers.get((iface_name, prop_name))
        if handler is not None:
            return bool(handler(path, iface_name, prop_name, value))
        return False

    def _on_method_call(
        self,
        _conn: Gio.DBusConnection,
        sender: str,
        path: str,
        iface_name: str,
        method_name: str,
        params: GLib.Variant,
        invocation: Gio.DBusMethodInvocation,
    ) -> None:
        if iface_name == "org.freedesktop.DBus.ObjectManager" and method_name == "GetManagedObjects":
            invocation.return_value(GLib.Variant("(a{oa{sa{sv}}})", (self.get_managed_objects(),)))
            return
        handler = self.method_handlers.get((iface_name, method_name))
        if handler is None:
            invocation.return_dbus_error(
                "org.freedesktop.DBus.Error.UnknownMethod",
                f"Unknown method {iface_name}.{method_name} on {path}",
            )
            return
        try:
            handler(sender, path, params, invocation)
        except Exception as exc:
            LOG.exception("Method %s.%s(%s) failed", iface_name, method_name, path)
            invocation.return_dbus_error(f"{self.bus_name}.Failed", str(exc))


# ---------------------------------------------------------------------------
# D-Bus Introspection XML Definitions
# ---------------------------------------------------------------------------

OM_XML = """
  <interface name="org.freedesktop.DBus.ObjectManager">
    <method name="GetManagedObjects">
      <arg type="a{oa{sa{sv}}}" name="objects" direction="out"/>
    </method>
    <signal name="InterfacesAdded">
      <arg type="o" name="object"/>
      <arg type="a{sa{sv}}" name="interfaces"/>
    </signal>
    <signal name="InterfacesRemoved">
      <arg type="o" name="object"/>
      <arg type="as" name="interfaces"/>
    </signal>
  </interface>
"""

NM_XML = f"""<node>
{OM_XML}
  <interface name="org.freedesktop.NetworkManager">
    <method name="Reload"><arg type="u" name="flags" direction="in"/></method>
    <method name="GetDevices"><arg type="ao" name="devices" direction="out"/></method>
    <method name="GetAllDevices"><arg type="ao" name="devices" direction="out"/></method>
    <method name="GetDeviceByIpIface">
      <arg type="s" name="iface" direction="in"/>
      <arg type="o" name="device" direction="out"/>
    </method>
    <method name="ActivateConnection">
      <arg type="o" name="connection" direction="in"/>
      <arg type="o" name="device" direction="in"/>
      <arg type="o" name="specific_object" direction="in"/>
      <arg type="o" name="active_connection" direction="out"/>
    </method>
    <method name="AddAndActivateConnection">
      <arg type="a{{sa{{sv}}}}" name="connection" direction="in"/>
      <arg type="o" name="device" direction="in"/>
      <arg type="o" name="specific_object" direction="in"/>
      <arg type="o" name="path" direction="out"/>
      <arg type="o" name="active_connection" direction="out"/>
    </method>
    <method name="AddAndActivateConnection2">
      <arg type="a{{sa{{sv}}}}" name="connection" direction="in"/>
      <arg type="o" name="device" direction="in"/>
      <arg type="o" name="specific_object" direction="in"/>
      <arg type="a{{sv}}" name="options" direction="in"/>
      <arg type="o" name="path" direction="out"/>
      <arg type="o" name="active_connection" direction="out"/>
      <arg type="a{{sv}}" name="result" direction="out"/>
    </method>
    <method name="DeactivateConnection"><arg type="o" name="active_connection" direction="in"/></method>
    <method name="Sleep"><arg type="b" name="sleep" direction="in"/></method>
    <method name="Enable"><arg type="b" name="enable" direction="in"/></method>
    <method name="GetPermissions"><arg type="a{{ss}}" name="permissions" direction="out"/></method>
    <method name="SetLogging">
      <arg type="s" name="level" direction="in"/>
      <arg type="s" name="domains" direction="in"/>
    </method>
    <method name="GetLogging">
      <arg type="s" name="level" direction="out"/>
      <arg type="s" name="domains" direction="out"/>
    </method>
    <method name="CheckConnectivity"><arg type="u" name="connectivity" direction="out"/></method>
    <method name="state"><arg type="u" name="state" direction="out"/></method>
    <signal name="CheckPermissions"/>
    <signal name="StateChanged"><arg type="u" name="state"/></signal>
    <signal name="DeviceAdded"><arg type="o" name="device_path"/></signal>
    <signal name="DeviceRemoved"><arg type="o" name="device_path"/></signal>
    <property type="ao" name="Devices" access="read"/>
    <property type="ao" name="AllDevices" access="read"/>
    <property type="ao" name="Checkpoints" access="read"/>
    <property type="b" name="NetworkingEnabled" access="read"/>
    <property type="b" name="WirelessEnabled" access="readwrite"/>
    <property type="b" name="WirelessHardwareEnabled" access="read"/>
    <property type="b" name="WwanEnabled" access="readwrite"/>
    <property type="b" name="WwanHardwareEnabled" access="read"/>
    <property type="b" name="WimaxEnabled" access="readwrite"/>
    <property type="b" name="WimaxHardwareEnabled" access="read"/>
    <property type="u" name="RadioFlags" access="read"/>
    <property type="ao" name="ActiveConnections" access="read"/>
    <property type="o" name="PrimaryConnection" access="read"/>
    <property type="o" name="ActivatingConnection" access="read"/>
    <property type="s" name="PrimaryConnectionType" access="read"/>
    <property type="u" name="Metered" access="read"/>
    <property type="b" name="Startup" access="read"/>
    <property type="s" name="Version" access="read"/>
    <property type="au" name="VersionInfo" access="read"/>
    <property type="au" name="Capabilities" access="read"/>
    <property type="u" name="State" access="read"/>
    <property type="u" name="Connectivity" access="read"/>
    <property type="b" name="ConnectivityCheckAvailable" access="read"/>
    <property type="b" name="ConnectivityCheckEnabled" access="readwrite"/>
    <property type="s" name="ConnectivityCheckUri" access="read"/>
    <property type="a{{sv}}" name="GlobalDnsConfiguration" access="readwrite"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.Settings">
    <method name="ListConnections"><arg type="ao" name="connections" direction="out"/></method>
    <method name="GetConnectionByUuid">
      <arg type="s" name="uuid" direction="in"/>
      <arg type="o" name="connection" direction="out"/>
    </method>
    <method name="AddConnection">
      <arg type="a{{sa{{sv}}}}" name="connection" direction="in"/>
      <arg type="o" name="path" direction="out"/>
    </method>
    <method name="AddConnectionUnsaved">
      <arg type="a{{sa{{sv}}}}" name="connection" direction="in"/>
      <arg type="o" name="path" direction="out"/>
    </method>
    <method name="AddConnection2">
      <arg type="a{{sa{{sv}}}}" name="settings" direction="in"/>
      <arg type="u" name="flags" direction="in"/>
      <arg type="a{{sv}}" name="args" direction="in"/>
      <arg type="o" name="path" direction="out"/>
      <arg type="a{{sv}}" name="result" direction="out"/>
    </method>
    <method name="LoadConnections">
      <arg type="as" name="filenames" direction="in"/>
      <arg type="b" name="status" direction="out"/>
      <arg type="as" name="failures" direction="out"/>
    </method>
    <method name="ReloadConnections"><arg type="b" name="status" direction="out"/></method>
    <method name="SaveHostname"><arg type="s" name="hostname" direction="in"/></method>
    <signal name="NewConnection"><arg type="o" name="connection"/></signal>
    <signal name="ConnectionRemoved"><arg type="o" name="connection"/></signal>
    <property type="ao" name="Connections" access="read"/>
    <property type="s" name="Hostname" access="read"/>
    <property type="b" name="CanModify" access="read"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.Settings.Connection">
    <method name="Update"><arg type="a{{sa{{sv}}}}" name="properties" direction="in"/></method>
    <method name="UpdateUnsaved"><arg type="a{{sa{{sv}}}}" name="properties" direction="in"/></method>
    <method name="Delete"/>
    <method name="GetSettings"><arg type="a{{sa{{sv}}}}" name="settings" direction="out"/></method>
    <method name="GetSecrets">
      <arg type="s" name="setting_name" direction="in"/>
      <arg type="a{{sa{{sv}}}}" name="secrets" direction="out"/>
    </method>
    <method name="ClearSecrets"/>
    <method name="Save"/>
    <method name="Update2">
      <arg type="a{{sa{{sv}}}}" name="settings" direction="in"/>
      <arg type="u" name="flags" direction="in"/>
      <arg type="a{{sv}}" name="args" direction="in"/>
      <arg type="a{{sv}}" name="result" direction="out"/>
    </method>
    <signal name="Updated"/>
    <signal name="Removed"/>
    <property type="b" name="Unsaved" access="read"/>
    <property type="u" name="Flags" access="read"/>
    <property type="s" name="Filename" access="read"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.AgentManager">
    <method name="Register"><arg type="s" name="identifier" direction="in"/></method>
    <method name="RegisterWithCapabilities">
      <arg type="s" name="identifier" direction="in"/>
      <arg type="u" name="capabilities" direction="in"/>
    </method>
    <method name="Unregister"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.Device">
    <method name="Reapply">
      <arg type="a{{sa{{sv}}}}" name="connection" direction="in"/>
      <arg type="t" name="version_id" direction="in"/>
      <arg type="u" name="flags" direction="in"/>
    </method>
    <method name="GetAppliedConnection">
      <arg type="u" name="flags" direction="in"/>
      <arg type="a{{sa{{sv}}}}" name="connection" direction="out"/>
      <arg type="t" name="version_id" direction="out"/>
    </method>
    <method name="Disconnect"/>
    <method name="Delete"/>
    <signal name="StateChanged">
      <arg type="u" name="new_state"/>
      <arg type="u" name="old_state"/>
      <arg type="u" name="reason"/>
    </signal>
    <property type="s" name="Udi" access="read"/>
    <property type="s" name="Path" access="read"/>
    <property type="s" name="Interface" access="read"/>
    <property type="s" name="IpInterface" access="read"/>
    <property type="s" name="Driver" access="read"/>
    <property type="s" name="DriverVersion" access="read"/>
    <property type="s" name="FirmwareVersion" access="read"/>
    <property type="u" name="Capabilities" access="read"/>
    <property type="u" name="Ip4Address" access="read"/>
    <property type="u" name="State" access="read"/>
    <property type="(uu)" name="StateReason" access="read"/>
    <property type="o" name="ActiveConnection" access="read"/>
    <property type="o" name="Ip4Config" access="read"/>
    <property type="o" name="Dhcp4Config" access="read"/>
    <property type="o" name="Ip6Config" access="read"/>
    <property type="o" name="Dhcp6Config" access="read"/>
    <property type="b" name="Managed" access="readwrite"/>
    <property type="b" name="Autoconnect" access="readwrite"/>
    <property type="b" name="FirmwareMissing" access="read"/>
    <property type="b" name="NmPluginMissing" access="read"/>
    <property type="u" name="DeviceType" access="read"/>
    <property type="ao" name="AvailableConnections" access="read"/>
    <property type="s" name="PhysicalPortId" access="read"/>
    <property type="u" name="Mtu" access="read"/>
    <property type="u" name="Metered" access="read"/>
    <property type="b" name="Real" access="read"/>
    <property type="u" name="Ip4Connectivity" access="read"/>
    <property type="u" name="Ip6Connectivity" access="read"/>
    <property type="u" name="InterfaceFlags" access="read"/>
    <property type="s" name="HwAddress" access="read"/>
    <property type="s" name="PermHwAddress" access="read"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.Device.Wireless">
    <method name="GetAccessPoints"><arg type="ao" name="access_points" direction="out"/></method>
    <method name="GetAllAccessPoints"><arg type="ao" name="access_points" direction="out"/></method>
    <method name="RequestScan"><arg type="a{{sv}}" name="options" direction="in"/></method>
    <signal name="AccessPointAdded"><arg type="o" name="access_point"/></signal>
    <signal name="AccessPointRemoved"><arg type="o" name="access_point"/></signal>
    <property type="s" name="HwAddress" access="read"/>
    <property type="s" name="PermHwAddress" access="read"/>
    <property type="u" name="Mode" access="read"/>
    <property type="u" name="Bitrate" access="read"/>
    <property type="ao" name="AccessPoints" access="read"/>
    <property type="o" name="ActiveAccessPoint" access="read"/>
    <property type="u" name="WirelessCapabilities" access="read"/>
    <property type="x" name="LastScan" access="read"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.Device.Statistics">
    <property type="u" name="RefreshRateMs" access="readwrite"/>
    <property type="t" name="RxBytes" access="read"/>
    <property type="t" name="TxBytes" access="read"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.AccessPoint">
    <property type="u" name="Flags" access="read"/>
    <property type="u" name="WpaFlags" access="read"/>
    <property type="u" name="RsnFlags" access="read"/>
    <property type="ay" name="Ssid" access="read"/>
    <property type="u" name="Frequency" access="read"/>
    <property type="s" name="HwAddress" access="read"/>
    <property type="u" name="Mode" access="read"/>
    <property type="u" name="MaxBitrate" access="read"/>
    <property type="y" name="Strength" access="read"/>
    <property type="i" name="LastSeen" access="read"/>
    <property type="u" name="Bandwidth" access="read"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.Connection.Active">
    <signal name="StateChanged">
      <arg type="u" name="state"/>
      <arg type="u" name="reason"/>
    </signal>
    <property type="o" name="Connection" access="read"/>
    <property type="o" name="SpecificObject" access="read"/>
    <property type="s" name="Id" access="read"/>
    <property type="s" name="Uuid" access="read"/>
    <property type="s" name="Type" access="read"/>
    <property type="ao" name="Devices" access="read"/>
    <property type="u" name="State" access="read"/>
    <property type="u" name="StateFlags" access="read"/>
    <property type="b" name="Default" access="read"/>
    <property type="o" name="Ip4Config" access="read"/>
    <property type="o" name="Dhcp4Config" access="read"/>
    <property type="b" name="Default6" access="read"/>
    <property type="o" name="Ip6Config" access="read"/>
    <property type="o" name="Dhcp6Config" access="read"/>
    <property type="b" name="Vpn" access="read"/>
    <property type="o" name="Master" access="read"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.IP4Config">
    <property type="aau" name="Addresses" access="read"/>
    <property type="aa{{sv}}" name="AddressData" access="read"/>
    <property type="s" name="Gateway" access="read"/>
    <property type="aau" name="Routes" access="read"/>
    <property type="aa{{sv}}" name="RouteData" access="read"/>
    <property type="au" name="Nameservers" access="read"/>
    <property type="aa{{sv}}" name="NameserverData" access="read"/>
    <property type="as" name="Domains" access="read"/>
    <property type="as" name="Searches" access="read"/>
    <property type="as" name="DnsOptions" access="read"/>
    <property type="i" name="DnsPriority" access="read"/>
    <property type="au" name="WinsServers" access="read"/>
    <property type="aa{{sv}}" name="WinsServerData" access="read"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.DHCP4Config">
    <property type="a{{sv}}" name="Options" access="read"/>
  </interface>

  <interface name="org.freedesktop.NetworkManager.IP6Config">
    <property type="a(ayuay)" name="Addresses" access="read"/>
    <property type="aa{{sv}}" name="AddressData" access="read"/>
    <property type="s" name="Gateway" access="read"/>
    <property type="a(ayuayu)" name="Routes" access="read"/>
    <property type="aa{{sv}}" name="RouteData" access="read"/>
    <property type="aay" name="Nameservers" access="read"/>
    <property type="as" name="Domains" access="read"/>
    <property type="as" name="Searches" access="read"/>
    <property type="as" name="DnsOptions" access="read"/>
    <property type="i" name="DnsPriority" access="read"/>
  </interface>
</node>"""

BLUEZ_XML = f"""<node>
{OM_XML}
  <interface name="org.bluez.AgentManager1">
    <method name="RegisterAgent">
      <arg type="o" name="agent" direction="in"/>
      <arg type="s" name="capability" direction="in"/>
    </method>
    <method name="UnregisterAgent">
      <arg type="o" name="agent" direction="in"/>
    </method>
    <method name="RequestDefaultAgent">
      <arg type="o" name="agent" direction="in"/>
    </method>
  </interface>

  <interface name="org.bluez.ProfileManager1">
    <method name="RegisterProfile">
      <arg type="o" name="profile" direction="in"/>
      <arg type="s" name="UUID" direction="in"/>
      <arg type="a{{sv}}" name="options" direction="in"/>
    </method>
    <method name="UnregisterProfile">
      <arg type="o" name="profile" direction="in"/>
    </method>
  </interface>

  <interface name="org.bluez.Adapter1">
    <method name="StartDiscovery"/>
    <method name="SetDiscoveryFilter"><arg type="a{{sv}}" name="properties" direction="in"/></method>
    <method name="StopDiscovery"/>
    <method name="RemoveDevice"><arg type="o" name="device" direction="in"/></method>
    <method name="GetDiscoveryFilters"><arg type="as" name="filters" direction="out"/></method>
    <property type="s" name="Address" access="read"/>
    <property type="s" name="AddressType" access="read"/>
    <property type="s" name="Name" access="read"/>
    <property type="s" name="Alias" access="readwrite"/>
    <property type="u" name="Class" access="read"/>
    <property type="b" name="Powered" access="readwrite"/>
    <property type="s" name="PowerState" access="read"/>
    <property type="b" name="Discoverable" access="readwrite"/>
    <property type="u" name="DiscoverableTimeout" access="readwrite"/>
    <property type="b" name="Pairable" access="readwrite"/>
    <property type="u" name="PairableTimeout" access="readwrite"/>
    <property type="b" name="Discovering" access="read"/>
    <property type="as" name="UUIDs" access="read"/>
    <property type="s" name="Modalias" access="read"/>
  </interface>

  <interface name="org.bluez.GattManager1"/>

  <interface name="org.bluez.LEAdvertisingManager1">
    <property type="y" name="ActiveInstances" access="read"/>
    <property type="y" name="SupportedInstances" access="read"/>
    <property type="as" name="SupportedIncludes" access="read"/>
    <property type="a{{sv}}" name="SupportedCapabilities" access="read"/>
  </interface>

  <interface name="org.bluez.Media1"/>

  <interface name="org.bluez.Device1">
    <method name="Disconnect"/>
    <method name="Connect"/>
    <method name="ConnectProfile"><arg type="s" name="UUID" direction="in"/></method>
    <method name="DisconnectProfile"><arg type="s" name="UUID" direction="in"/></method>
    <method name="Pair"/>
    <method name="CancelPairing"/>
    <property type="s" name="Address" access="read"/>
    <property type="s" name="AddressType" access="read"/>
    <property type="s" name="Name" access="read"/>
    <property type="s" name="Alias" access="readwrite"/>
    <property type="u" name="Class" access="read"/>
    <property type="q" name="Appearance" access="read"/>
    <property type="s" name="Icon" access="read"/>
    <property type="b" name="Paired" access="read"/>
    <property type="b" name="Bonded" access="read"/>
    <property type="b" name="Trusted" access="readwrite"/>
    <property type="b" name="Blocked" access="readwrite"/>
    <property type="b" name="WakeAllowed" access="readwrite"/>
    <property type="b" name="LegacyPairing" access="read"/>
    <property type="n" name="RSSI" access="read"/>
    <property type="b" name="Connected" access="read"/>
    <property type="as" name="UUIDs" access="read"/>
    <property type="o" name="Adapter" access="read"/>
    <property type="b" name="ServicesResolved" access="read"/>
    <property type="s" name="Modalias" access="read"/>
  </interface>

  <interface name="org.bluez.Battery1">
    <property type="y" name="Percentage" access="read"/>
  </interface>
</node>"""

LOCALE1_XML = """<node>
  <interface name="org.freedesktop.locale1">
    <method name="SetLocale">
      <arg type="as" name="locale" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetVConsoleKeyboard">
      <arg type="s" name="keymap" direction="in"/>
      <arg type="s" name="keymap_toggle" direction="in"/>
      <arg type="b" name="convert" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetX11Keyboard">
      <arg type="s" name="layout" direction="in"/>
      <arg type="s" name="model" direction="in"/>
      <arg type="s" name="variant" direction="in"/>
      <arg type="s" name="options" direction="in"/>
      <arg type="b" name="convert" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <property type="as" name="Locale" access="read"/>
    <property type="s" name="X11Layout" access="read"/>
    <property type="s" name="X11Model" access="read"/>
    <property type="s" name="X11Variant" access="read"/>
    <property type="s" name="X11Options" access="read"/>
    <property type="s" name="VConsoleKeymap" access="read"/>
    <property type="s" name="VConsoleKeymapToggle" access="read"/>
  </interface>
</node>"""

HOSTNAME1_XML = """<node>
  <interface name="org.freedesktop.hostname1">
    <method name="SetHostname">
      <arg type="s" name="hostname" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetStaticHostname">
      <arg type="s" name="hostname" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetPrettyHostname">
      <arg type="s" name="hostname" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetIconName">
      <arg type="s" name="icon" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetChassis">
      <arg type="s" name="chassis" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetDeployment">
      <arg type="s" name="deployment" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetLocation">
      <arg type="s" name="location" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="GetProductUUID">
      <arg type="b" name="interactive" direction="in"/>
      <arg type="ay" name="uuid" direction="out"/>
    </method>
    <method name="GetHardwareSerial">
      <arg type="s" name="serial" direction="out"/>
    </method>
    <method name="Describe">
      <arg type="s" name="json" direction="out"/>
    </method>
    <property type="s" name="Hostname" access="read"/>
    <property type="s" name="StaticHostname" access="read"/>
    <property type="s" name="PrettyHostname" access="read"/>
    <property type="s" name="DefaultHostname" access="read"/>
    <property type="s" name="HostnameSource" access="read"/>
    <property type="s" name="IconName" access="read"/>
    <property type="s" name="Chassis" access="read"/>
    <property type="s" name="Deployment" access="read"/>
    <property type="s" name="Location" access="read"/>
    <property type="s" name="KernelName" access="read"/>
    <property type="s" name="KernelRelease" access="read"/>
    <property type="s" name="KernelVersion" access="read"/>
    <property type="s" name="OperatingSystemPrettyName" access="read"/>
    <property type="s" name="OperatingSystemCPEName" access="read"/>
    <property type="t" name="OperatingSystemSupportEnd" access="read"/>
    <property type="s" name="HomeURL" access="read"/>
    <property type="s" name="HardwareVendor" access="read"/>
    <property type="s" name="HardwareModel" access="read"/>
    <property type="s" name="FirmwareVersion" access="read"/>
    <property type="s" name="FirmwareVendor" access="read"/>
    <property type="t" name="FirmwareDate" access="read"/>
    <property type="ay" name="MachineID" access="read"/>
  </interface>
</node>"""

TIMEDATE1_XML = """<node>
  <interface name="org.freedesktop.timedate1">
    <method name="SetTime">
      <arg type="x" name="usec_utc" direction="in"/>
      <arg type="b" name="relative" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetTimezone">
      <arg type="s" name="timezone" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetLocalRTC">
      <arg type="b" name="local_rtc" direction="in"/>
      <arg type="b" name="fix_system" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="SetNTP">
      <arg type="b" name="use_ntp" direction="in"/>
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="ListTimezones">
      <arg type="as" name="timezones" direction="out"/>
    </method>
    <property type="s" name="Timezone" access="read"/>
    <property type="b" name="LocalRTC" access="read"/>
    <property type="b" name="CanNTP" access="read"/>
    <property type="b" name="NTP" access="read"/>
    <property type="b" name="NTPSynchronized" access="read"/>
    <property type="t" name="TimeUSec" access="read"/>
    <property type="t" name="RTCTimeUSec" access="read"/>
  </interface>
</node>"""

DESKTOP_XML = """<node>
  <interface name="org.xiaomi.Sheng.Desktop">
    <method name="Restart">
      <arg type="b" name="ok" direction="out"/>
      <arg type="s" name="message" direction="out"/>
    </method>
    <method name="RestartPlasma">
      <arg type="b" name="ok" direction="out"/>
      <arg type="s" name="message" direction="out"/>
    </method>
    <method name="Stop">
      <arg type="b" name="ok" direction="out"/>
      <arg type="s" name="message" direction="out"/>
    </method>
    <method name="Status">
      <arg type="s" name="status_json" direction="out"/>
    </method>
    <property type="s" name="State" access="read"/>
    <property type="s" name="Backend" access="read"/>
  </interface>
</node>"""

LOGIN1_XML = """<node>
  <interface name="org.freedesktop.login1.Manager">
    <method name="PowerOff">
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="PowerOffWithFlags">
      <arg type="t" name="flags" direction="in"/>
    </method>
    <method name="Reboot">
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="RebootWithFlags">
      <arg type="t" name="flags" direction="in"/>
    </method>
    <method name="Halt">
      <arg type="b" name="interactive" direction="in"/>
    </method>
    <method name="HaltWithFlags">
      <arg type="t" name="flags" direction="in"/>
    </method>
    <method name="CanPowerOff">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="CanReboot">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="CanHalt">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="CanSuspend">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="CanHibernate">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="CanHybridSleep">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="CanSuspendThenHibernate">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="CanRebootToFirmwareSetup">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="CanRebootToBootLoaderMenu">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="CanRebootToBootLoaderEntry">
      <arg type="s" name="result" direction="out"/>
    </method>
    <method name="Inhibit">
      <arg type="s" name="what" direction="in"/>
      <arg type="s" name="who" direction="in"/>
      <arg type="s" name="why" direction="in"/>
      <arg type="s" name="mode" direction="in"/>
      <arg type="h" name="pipe_fd" direction="out"/>
    </method>
    <method name="ListInhibitors">
      <arg type="a(ssssuu)" name="inhibitors" direction="out"/>
    </method>
    <signal name="PrepareForShutdown">
      <arg type="b" name="start"/>
    </signal>
    <signal name="PrepareForSleep">
      <arg type="b" name="start"/>
    </signal>
    <property type="b" name="PreparingForShutdown" access="read"/>
    <property type="b" name="PreparingForSleep" access="read"/>
    <property type="s" name="BlockInhibited" access="read"/>
    <property type="s" name="DelayInhibited" access="read"/>
    <property type="b" name="Docked" access="read"/>
    <property type="b" name="LidClosed" access="read"/>
    <property type="b" name="OnExternalPower" access="read"/>
  </interface>
</node>"""


# ---------------------------------------------------------------------------
# NetworkManager Bridge
# ---------------------------------------------------------------------------


@dataclass
class _SavedConn:
    path: str
    conn_uuid: str
    net_id: int
    ssid: str
    ssid_hex: str
    security: str
    settings: dict[str, dict[str, GLib.Variant]]


class NetworkManagerBridge(DBusServiceBase):
    """Implements org.freedesktop.NetworkManager backed by Android WifiController."""

    PERMISSIONS = {
        "org.freedesktop.NetworkManager.enable-disable-network": "yes",
        "org.freedesktop.NetworkManager.enable-disable-wifi": "yes",
        "org.freedesktop.NetworkManager.enable-disable-wwan": "yes",
        "org.freedesktop.NetworkManager.enable-disable-wimax": "yes",
        "org.freedesktop.NetworkManager.sleep-wake": "yes",
        "org.freedesktop.NetworkManager.network-control": "yes",
        "org.freedesktop.NetworkManager.wifi.share.protected": "yes",
        "org.freedesktop.NetworkManager.wifi.share.open": "yes",
        "org.freedesktop.NetworkManager.settings.modify.system": "yes",
        "org.freedesktop.NetworkManager.settings.modify.own": "yes",
        "org.freedesktop.NetworkManager.settings.modify.hostname": "yes",
        "org.freedesktop.NetworkManager.settings.modify.global-dns": "yes",
        "org.freedesktop.NetworkManager.reload": "yes",
        "org.freedesktop.NetworkManager.checkpoint-rollback": "yes",
        "org.freedesktop.NetworkManager.enable-disable-statistics": "yes",
        "org.freedesktop.NetworkManager.enable-disable-connectivity-check": "yes",
        "org.freedesktop.NetworkManager.wifi.scan": "yes",
    }

    def __init__(self, sysctrl: SysCtrlClient, executor: ThreadPoolExecutor):
        super().__init__("org.freedesktop.NetworkManager", NM_XML, om_path=NM_OM_PATH)
        self.sysctrl = sysctrl
        self.executor = executor

        self._ap_ids: dict[str, str] = {}  # key(bssid|ssidHex) -> path
        self._ap_next = 1
        self._ap_data: dict[str, dict[str, Any]] = {}

        self._conns_by_key: dict[str, _SavedConn] = {}  # key(ssidHex|security) -> _SavedConn
        self._conns_by_path: dict[str, _SavedConn] = {}
        self._conns_by_uuid: dict[str, _SavedConn] = {}
        self._conn_next = 1

        self._secret_agents: list[tuple[str, str, int]] = []  # [(bus_name, identifier, caps)]
        self._last_nm_state = 20
        self._last_dev_state = 20
        self._last_ac_state = 0
        self._has_ac = False
        self._has_ip4 = False
        self._has_ip6 = False
        self._stats_timer_id = 0
        self._refresh_rate_ms = 0
        self._last_status: dict[str, Any] = {}

        self._bind_handlers()

    def _bind_handlers(self) -> None:
        nm = "org.freedesktop.NetworkManager"
        st = "org.freedesktop.NetworkManager.Settings"
        sc = "org.freedesktop.NetworkManager.Settings.Connection"
        am = "org.freedesktop.NetworkManager.AgentManager"
        dv = "org.freedesktop.NetworkManager.Device"
        wl = "org.freedesktop.NetworkManager.Device.Wireless"

        self.method_handlers.update({
            (nm, "Reload"): lambda _s, _p, _a, inv: inv.return_value(None),
            (nm, "GetDevices"): lambda _s, _p, _a, inv: inv.return_value(GLib.Variant("(ao)", ([NM_DEV_PATH],))),
            (nm, "GetAllDevices"): lambda _s, _p, _a, inv: inv.return_value(GLib.Variant("(ao)", ([NM_DEV_PATH],))),
            (nm, "GetDeviceByIpIface"): self._m_get_dev_by_iface,
            (nm, "ActivateConnection"): self._m_activate_connection,
            (nm, "AddAndActivateConnection"): self._m_add_and_activate,
            (nm, "AddAndActivateConnection2"): self._m_add_and_activate2,
            (nm, "DeactivateConnection"): self._m_deactivate_connection,
            (nm, "Sleep"): lambda _s, _p, _a, inv: inv.return_value(None),
            (nm, "Enable"): lambda _s, _p, _a, inv: inv.return_value(None),
            (nm, "GetPermissions"): lambda _s, _p, _a, inv: inv.return_value(GLib.Variant("(a{ss})", (self.PERMISSIONS,))),
            (nm, "SetLogging"): lambda _s, _p, _a, inv: inv.return_value(None),
            (nm, "GetLogging"): lambda _s, _p, _a, inv: inv.return_value(GLib.Variant("(ss)", ("INFO", "WIFI"))),
            (nm, "CheckConnectivity"): lambda _s, _p, _a, inv: inv.return_value(
                GLib.Variant("(u)", (self.get_prop_val(NM_PATH, nm, "Connectivity", 1),))
            ),
            (nm, "state"): lambda _s, _p, _a, inv: inv.return_value(
                GLib.Variant("(u)", (self.get_prop_val(NM_PATH, nm, "State", 20),))
            ),
            (st, "ListConnections"): lambda _s, _p, _a, inv: inv.return_value(
                GLib.Variant("(ao)", (list(self._conns_by_path.keys()),))
            ),
            (st, "GetConnectionByUuid"): self._m_get_conn_by_uuid,
            (st, "AddConnection"): self._m_add_connection,
            (st, "AddConnectionUnsaved"): self._m_add_connection,
            (st, "AddConnection2"): self._m_add_connection2,
            (st, "LoadConnections"): lambda _s, _p, _a, inv: inv.return_value(GLib.Variant("(bas)", (True, []))),
            (st, "ReloadConnections"): lambda _s, _p, _a, inv: inv.return_value(GLib.Variant("(b)", (True,))),
            (st, "SaveHostname"): lambda _s, _p, _a, inv: inv.return_value(None),
            (sc, "Update"): lambda _s, _p, _a, inv: inv.return_value(None),
            (sc, "UpdateUnsaved"): lambda _s, _p, _a, inv: inv.return_value(None),
            (sc, "Delete"): self._m_conn_delete,
            (sc, "GetSettings"): self._m_conn_get_settings,
            (sc, "GetSecrets"): self._m_conn_get_secrets,
            (sc, "ClearSecrets"): lambda _s, _p, _a, inv: inv.return_value(None),
            (sc, "Save"): lambda _s, _p, _a, inv: inv.return_value(None),
            (sc, "Update2"): lambda _s, _p, _a, inv: inv.return_value(GLib.Variant("(a{sv})", ({},))),
            (am, "Register"): self._m_agent_register,
            (am, "RegisterWithCapabilities"): self._m_agent_register_caps,
            (am, "Unregister"): self._m_agent_unregister,
            (dv, "Reapply"): lambda _s, _p, _a, inv: inv.return_value(None),
            (dv, "GetAppliedConnection"): self._m_dev_get_applied_connection,
            (dv, "Disconnect"): self._m_dev_disconnect,
            (dv, "Delete"): lambda _s, _p, _a, inv: inv.return_dbus_error(f"{nm}.Error", "Cannot delete physical device"),
            (wl, "GetAccessPoints"): self._m_get_aps,
            (wl, "GetAllAccessPoints"): self._m_get_aps,
            (wl, "RequestScan"): self._m_request_scan,
        })

        self.set_handlers.update({
            (nm, "WirelessEnabled"): self._set_wireless_enabled,
            (nm, "WwanEnabled"): lambda *_a: True,
            (nm, "WimaxEnabled"): lambda *_a: True,
            (nm, "ConnectivityCheckEnabled"): lambda *_a: True,
            (nm, "GlobalDnsConfiguration"): lambda *_a: True,
            (dv, "Managed"): lambda *_a: True,
            (dv, "Autoconnect"): lambda *_a: True,
            ("org.freedesktop.NetworkManager.Device.Statistics", "RefreshRateMs"): self._set_stats_refresh,
        })

    def init_objects(self) -> None:
        self.register_object(NM_OM_PATH, {"org.freedesktop.DBus.ObjectManager": {}}, emit_om_signal=False)
        self.register_object(NM_PATH, {
            "org.freedesktop.NetworkManager": {
                "Devices": ("ao", [NM_DEV_PATH]),
                "AllDevices": ("ao", [NM_DEV_PATH]),
                "Checkpoints": ("ao", []),
                "NetworkingEnabled": ("b", True),
                "WirelessEnabled": ("b", True),
                "WirelessHardwareEnabled": ("b", True),
                "WwanEnabled": ("b", False),
                "WwanHardwareEnabled": ("b", False),
                "WimaxEnabled": ("b", False),
                "WimaxHardwareEnabled": ("b", False),
                "RadioFlags": ("u", 1),
                "ActiveConnections": ("ao", []),
                "PrimaryConnection": ("o", "/"),
                "ActivatingConnection": ("o", "/"),
                "PrimaryConnectionType": ("s", ""),
                "Metered": ("u", 0),
                "Startup": ("b", False),
                "Version": ("s", "1.52.1"),
                "VersionInfo": ("au", [1, 52, 1, 0]),
                "Capabilities": ("au", [1]),
                "State": ("u", 20),
                "Connectivity": ("u", 1),
                "ConnectivityCheckAvailable": ("b", False),
                "ConnectivityCheckEnabled": ("b", False),
                "ConnectivityCheckUri": ("s", ""),
                "GlobalDnsConfiguration": ("a{sv}", {}),
            },
        }, emit_om_signal=False)
        self.register_object(NM_SETTINGS_PATH, {
            "org.freedesktop.NetworkManager.Settings": {
                "Connections": ("ao", []),
                "Hostname": ("s", self._read_hostname()),
                "CanModify": ("b", True),
            },
        }, emit_om_signal=True)
        self.register_object(NM_AGENT_MGR_PATH, {
            "org.freedesktop.NetworkManager.AgentManager": {},
        }, emit_om_signal=True)
        self.register_object(NM_DEV_PATH, {
            "org.freedesktop.NetworkManager.Device": {
                "Udi": ("s", "/sys/devices/virtual/net/wlan0"),
                "Path": ("s", "/sys/class/net/wlan0"),
                "Interface": ("s", "wlan0"),
                "IpInterface": ("s", ""),
                "Driver": ("s", self._read_wifi_driver()),
                "DriverVersion": ("s", "1.0"),
                "FirmwareVersion": ("s", ""),
                "Capabilities": ("u", 1),
                "Ip4Address": ("u", 0),
                "State": ("u", 30),
                "StateReason": ("(uu)", (30, 0)),
                "ActiveConnection": ("o", "/"),
                "Ip4Config": ("o", "/"),
                "Dhcp4Config": ("o", "/"),
                "Ip6Config": ("o", "/"),
                "Dhcp6Config": ("o", "/"),
                "Managed": ("b", True),
                "Autoconnect": ("b", True),
                "FirmwareMissing": ("b", False),
                "NmPluginMissing": ("b", False),
                "DeviceType": ("u", 2),
                "AvailableConnections": ("ao", []),
                "PhysicalPortId": ("s", ""),
                "Mtu": ("u", 1500),
                "Metered": ("u", 0),
                "Real": ("b", True),
                "Ip4Connectivity": ("u", 1),
                "Ip6Connectivity": ("u", 1),
                "InterfaceFlags": ("u", 0),
                "HwAddress": ("s", "00:00:00:00:00:00"),
                "PermHwAddress": ("s", "00:00:00:00:00:00"),
            },
            "org.freedesktop.NetworkManager.Device.Wireless": {
                "HwAddress": ("s", "00:00:00:00:00:00"),
                "PermHwAddress": ("s", "00:00:00:00:00:00"),
                "Mode": ("u", 2),
                "Bitrate": ("u", 0),
                "AccessPoints": ("ao", []),
                "ActiveAccessPoint": ("o", "/"),
                "WirelessCapabilities": ("u", 0x1E3F),
                "LastScan": ("x", -1),
            },
            "org.freedesktop.NetworkManager.Device.Statistics": {
                "RefreshRateMs": ("u", 0),
                "RxBytes": ("t", 0),
                "TxBytes": ("t", 0),
            },
        }, emit_om_signal=True)

    @staticmethod
    def _read_hostname() -> str:
        try:
            with open("/etc/hostname", encoding="utf-8") as f:
                name = f.read().strip()
                if name:
                    return name
        except OSError:
            pass
        return socket.gethostname() or "sheng"

    @staticmethod
    def _read_wifi_driver() -> str:
        try:
            target = os.readlink("/sys/class/net/wlan0/device/driver")
            return os.path.basename(target) or "icnss2"
        except OSError:
            return "icnss2"

    @staticmethod
    def _read_iface_bytes(iface: str) -> tuple[int, int]:
        rx = tx = 0
        try:
            with open(f"/sys/class/net/{iface}/statistics/rx_bytes", encoding="utf-8") as f:
                rx = int(f.read().strip())
        except (OSError, ValueError):
            pass
        try:
            with open(f"/sys/class/net/{iface}/statistics/tx_bytes", encoding="utf-8") as f:
                tx = int(f.read().strip())
        except (OSError, ValueError):
            pass
        return rx, tx

    # ---- RPC Sync ----

    def apply_status(self, st: dict[str, Any]) -> None:
        self._last_status = st
        iface = st.get("iface") or "wlan0"
        enabled = bool(st.get("enabled", False))
        connected = bool(st.get("connected", False))
        state_str = str(st.get("state", "")).upper()
        connecting = (not connected) and enabled and state_str in (
            "CONNECTING", "ASSOCIATING", "ASSOCIATED", "FOUR_WAY_HANDSHAKE",
            "GROUP_HANDSHAKE", "AUTHENTICATING", "OBTAINING_IPADDR",
        )
        mac = str(st.get("mac") or "02:00:00:00:00:00").upper()
        ipv4 = str(st.get("ipv4") or "")
        prefix4 = int(st.get("prefixLen") or 24)
        gw4 = str(st.get("gateway") or "")
        dns4 = [str(x) for x in (st.get("dns") or []) if x]
        ipv6 = str(st.get("ipv6") or "")
        prefix6 = int(st.get("ipv6PrefixLen") or 64)
        gw6 = str(st.get("ipv6Gateway") or "")
        dns6 = [str(x) for x in (st.get("dns6") or []) if x]
        portal = bool(st.get("portal", False))
        validated = bool(st.get("validated", False))
        link_speed = int(st.get("linkSpeedMbps") or 0)
        rx_bytes = int(st.get("rxBytes") or 0)
        tx_bytes = int(st.get("txBytes") or 0)
        if rx_bytes == 0 and tx_bytes == 0:
            rx_bytes, tx_bytes = self._read_iface_bytes(iface)

        # 1. Reconcile Saved Connections (Settings/*)
        saved_list = list(st.get("savedNetworks") or [])
        active_ssid_hex = str(st.get("ssidHex") or "")
        active_ssid = str(st.get("ssid") or "")
        active_sec = str(st.get("security") or "open")
        active_net_id = int(st.get("netId") if st.get("netId") is not None else -1)

        if connected and active_ssid_hex:
            # Ensure active connection is always represented in saved list
            if not any(s.get("ssidHex") == active_ssid_hex for s in saved_list):
                saved_list.append({
                    "netId": active_net_id,
                    "ssid": active_ssid,
                    "ssidHex": active_ssid_hex,
                    "security": active_sec,
                })

        wanted_conn_keys: set[str] = set()
        new_conns_paths: list[str] = []
        removed_conns_paths: list[str] = []

        for item in saved_list:
            s_hex = str(item.get("ssidHex") or "")
            if not s_hex:
                s_hex = str(item.get("ssid") or "").encode("utf-8").hex()
            s_sec = self._normalize_security(str(item.get("security") or "open"))
            s_name = str(item.get("ssid") or _ssid_str_from_bytes(_ssid_bytes_from_hex(s_hex)))
            net_id = int(item.get("netId") if item.get("netId") is not None else -1)
            key = f"{s_hex}|{s_sec}"
            wanted_conn_keys.add(key)

            sc = self._conns_by_key.get(key)
            settings_dict = self._build_nm_settings(s_name, s_hex, s_sec, iface, None)
            if sc is None:
                c_uuid = str(uuid.uuid5(UUID_NS, f"wifi:{key}"))
                settings_dict["connection"]["uuid"] = GLib.Variant("s", c_uuid)
                c_path = f"{NM_SETTINGS_PATH}/{self._conn_next}"
                self._conn_next += 1
                sc = _SavedConn(
                    path=c_path,
                    conn_uuid=c_uuid,
                    net_id=net_id,
                    ssid=s_name,
                    ssid_hex=s_hex,
                    security=s_sec,
                    settings=settings_dict,
                )
                self._conns_by_key[key] = sc
                self._conns_by_path[c_path] = sc
                self._conns_by_uuid[c_uuid] = sc
                self.register_object(c_path, {
                    "org.freedesktop.NetworkManager.Settings.Connection": {
                        "Unsaved": ("b", False),
                        "Flags": ("u", 0),
                        "Filename": ("s", ""),
                    }
                }, emit_om_signal=True)
                new_conns_paths.append(c_path)
            else:
                changed = (sc.net_id != net_id or sc.ssid != s_name)
                sc.net_id = net_id
                sc.ssid = s_name
                settings_dict["connection"]["uuid"] = GLib.Variant("s", sc.conn_uuid)
                sc.settings = settings_dict
                if changed:
                    self.emit_signal(sc.path, "org.freedesktop.NetworkManager.Settings.Connection", "Updated", None)

        for key in list(self._conns_by_key.keys()):
            if key not in wanted_conn_keys:
                sc = self._conns_by_key.pop(key)
                self._conns_by_path.pop(sc.path, None)
                self._conns_by_uuid.pop(sc.conn_uuid, None)
                self.unregister_object(sc.path, emit_om_signal=True)
                self.emit_signal(sc.path, "org.freedesktop.NetworkManager.Settings.Connection", "Removed", None)
                removed_conns_paths.append(sc.path)

        all_conn_paths = list(self._conns_by_path.keys())
        self.set_props(NM_SETTINGS_PATH, "org.freedesktop.NetworkManager.Settings", {
            "Connections": ("ao", all_conn_paths),
            "Hostname": ("s", self._read_hostname()),
        })
        for cp in new_conns_paths:
            self.emit_signal(NM_SETTINGS_PATH, "org.freedesktop.NetworkManager.Settings", "NewConnection", GLib.Variant("(o)", (cp,)))
        for cp in removed_conns_paths:
            self.emit_signal(NM_SETTINGS_PATH, "org.freedesktop.NetworkManager.Settings", "ConnectionRemoved", GLib.Variant("(o)", (cp,)))

        # 2. Reconcile AccessPoints
        scans = list(st.get("scanResults") or [])
        active_bssid = str(st.get("bssid") or "").upper()
        if connected and active_bssid and active_ssid_hex:
            if not any(str(ap.get("bssid") or "").upper() == active_bssid and str(ap.get("ssidHex") or "") == active_ssid_hex for ap in scans):
                scans.insert(0, {
                    "ssidHex": active_ssid_hex,
                    "ssid": active_ssid,
                    "bssid": active_bssid,
                    "freq": int(st.get("freq") or 2412),
                    "rssi": int(st.get("rssi") or -55),
                    "security": active_sec,
                    "flags": "",
                })

        wanted_ap_keys: set[str] = set()
        scanned_ssid_hexes: set[str] = set()
        added_aps: list[str] = []
        removed_aps: list[str] = []
        active_ap_path = "/"

        for ap in scans:
            s_hex = str(ap.get("ssidHex") or "")
            bssid = str(ap.get("bssid") or "").upper()
            if not bssid:
                continue
            ap_key = f"{bssid}|{s_hex}"
            if ap_key in wanted_ap_keys:
                continue
            wanted_ap_keys.add(ap_key)
            if s_hex:
                scanned_ssid_hexes.add(s_hex)

            ap_path = self._ap_ids.get(ap_key)
            is_new = ap_path is None
            if is_new:
                ap_path = f"/org/freedesktop/NetworkManager/AccessPoint/{self._ap_next}"
                self._ap_next += 1
                self._ap_ids[ap_key] = ap_path

            self._ap_data[ap_path] = ap
            ssid_raw = _ssid_bytes_from_hex(s_hex, str(ap.get("ssid") or ""))
            flags, wpa_flags, rsn_flags = self._ap_security_flags(
                str(ap.get("security") or "open"), str(ap.get("flags") or "")
            )
            props = {
                "Flags": ("u", flags),
                "WpaFlags": ("u", wpa_flags),
                "RsnFlags": ("u", rsn_flags),
                "Ssid": ("ay", ssid_raw),
                "Frequency": ("u", int(ap.get("freq") or 2412)),
                "HwAddress": ("s", bssid),
                "Mode": ("u", 2),
                "MaxBitrate": ("u", max(54000, link_speed * 1000) if bssid == active_bssid else 54000),
                "Strength": ("y", _rssi_to_strength(int(ap.get("rssi") or -70))),
                "LastSeen": ("i", int(time.monotonic())),
                "Bandwidth": ("u", 80 if int(ap.get("freq") or 0) > 5000 else 20),
            }
            if is_new:
                self.register_object(ap_path, {"org.freedesktop.NetworkManager.AccessPoint": props}, emit_om_signal=True)
                added_aps.append(ap_path)
            else:
                self.set_props(ap_path, "org.freedesktop.NetworkManager.AccessPoint", props)

            if connected and active_bssid and bssid == active_bssid and (not active_ssid_hex or s_hex == active_ssid_hex):
                active_ap_path = ap_path
            elif connected and active_ap_path == "/" and active_ssid_hex and s_hex == active_ssid_hex:
                active_ap_path = ap_path

        for ap_key in list(self._ap_ids.keys()):
            if ap_key not in wanted_ap_keys:
                ap_path = self._ap_ids.pop(ap_key)
                self._ap_data.pop(ap_path, None)
                self.unregister_object(ap_path, emit_om_signal=True)
                removed_aps.append(ap_path)

        ap_paths = list(self._ap_ids.values())
        avail_conns = [
            sc.path for sc in self._conns_by_path.values()
            if sc.ssid_hex in scanned_ssid_hexes or (connected and sc.ssid_hex == active_ssid_hex)
        ]

        # 3. IP4 / IP6 / DHCP4 / ActiveConnection objects
        ip4_path = "/"
        dhcp4_path = "/"
        ip6_path = "/"
        ac_path = "/"

        if connected and ipv4:
            ip4_path = NM_IP4_PATH
            dhcp4_path = NM_DHCP4_PATH
            u32_addr = _ip4_to_u32(ipv4)
            u32_gw = _ip4_to_u32(gw4) if gw4 else 0
            u32_ns = [_ip4_to_u32(d) for d in dns4 if _ip4_to_u32(d) != 0]
            ip4_props = {
                "Addresses": ("aau", [[u32_addr, prefix4, u32_gw]] if u32_addr else []),
                "AddressData": ("aa{sv}", [{"address": _var("s", ipv4), "prefix": _var("u", prefix4)}]),
                "Gateway": ("s", gw4),
                "Routes": ("aau", [[0, 0, u32_gw, 600]] if u32_gw else []),
                "RouteData": ("aa{sv}", [{"dest": _var("s", "0.0.0.0"), "prefix": _var("u", 0), "next-hop": _var("s", gw4)}] if gw4 else []),
                "Nameservers": ("au", u32_ns),
                "NameserverData": ("aa{sv}", [{"address": _var("s", d)} for d in dns4]),
                "Domains": ("as", []),
                "Searches": ("as", []),
                "DnsOptions": ("as", []),
                "DnsPriority": ("i", 600),
                "WinsServers": ("au", []),
                "WinsServerData": ("aa{sv}", []),
            }
            if not self._has_ip4:
                self.register_object(NM_IP4_PATH, {"org.freedesktop.NetworkManager.IP4Config": ip4_props}, emit_om_signal=True)
                self.register_object(NM_DHCP4_PATH, {
                    "org.freedesktop.NetworkManager.DHCP4Config": {
                        "Options": ("a{sv}", {
                            "ip_address": _var("s", ipv4),
                            "routers": _var("s", gw4),
                            "domain_name_servers": _var("s", " ".join(dns4)),
                        }),
                    }
                }, emit_om_signal=True)
                self._has_ip4 = True
            else:
                self.set_props(NM_IP4_PATH, "org.freedesktop.NetworkManager.IP4Config", ip4_props)
                self.set_props(NM_DHCP4_PATH, "org.freedesktop.NetworkManager.DHCP4Config", {
                    "Options": ("a{sv}", {
                        "ip_address": _var("s", ipv4),
                        "routers": _var("s", gw4),
                        "domain_name_servers": _var("s", " ".join(dns4)),
                    }),
                })
        elif self._has_ip4:
            self.unregister_object(NM_IP4_PATH, emit_om_signal=True)
            self.unregister_object(NM_DHCP4_PATH, emit_om_signal=True)
            self._has_ip4 = False

        if connected and ipv6:
            ip6_raw = _ip6_to_bytes(ipv6)
            if ip6_raw:
                ip6_path = NM_IP6_PATH
                gw6_raw = _ip6_to_bytes(gw6) if gw6 else b"\x00" * 16
                dns6_raw = [_ip6_to_bytes(d) for d in dns6 if _ip6_to_bytes(d)]
                ip6_props = {
                    "Addresses": ("a(ayuay)", [(ip6_raw, prefix6, gw6_raw)]),
                    "AddressData": ("aa{sv}", [{"address": _var("s", ipv6), "prefix": _var("u", prefix6)}]),
                    "Gateway": ("s", gw6),
                    "Routes": ("a(ayuayu)", []),
                    "RouteData": ("aa{sv}", []),
                    "Nameservers": ("aay", dns6_raw),
                    "Domains": ("as", []),
                    "Searches": ("as", []),
                    "DnsOptions": ("as", []),
                    "DnsPriority": ("i", 600),
                }
                if not self._has_ip6:
                    self.register_object(NM_IP6_PATH, {"org.freedesktop.NetworkManager.IP6Config": ip6_props}, emit_om_signal=True)
                    self._has_ip6 = True
                else:
                    self.set_props(NM_IP6_PATH, "org.freedesktop.NetworkManager.IP6Config", ip6_props)
        elif self._has_ip6:
            self.unregister_object(NM_IP6_PATH, emit_om_signal=True)
            self._has_ip6 = False

        # Determine active SavedConn & States
        active_sc = self._find_conn_for_active(active_ssid_hex, active_net_id, active_sec)
        if connected:
            dev_state = 100  # ACTIVATED
            ac_state = 2     # ACTIVATED
            nm_state = 60 if portal else 70  # CONNECTED_SITE vs CONNECTED_GLOBAL
            connectivity = 2 if portal else (4 if (validated or ipv4) else 3)
        elif connecting:
            dev_state = 50   # CONFIG
            ac_state = 1     # ACTIVATING
            nm_state = 40    # CONNECTING
            connectivity = 1
        elif enabled:
            dev_state = 30   # DISCONNECTED
            ac_state = 0
            nm_state = 30    # DISCONNECTED
            connectivity = 1
        else:
            dev_state = 20   # UNAVAILABLE
            ac_state = 0
            nm_state = 20    # ASLEEP
            connectivity = 1

        if connected or connecting:
            ac_path = NM_AC_PATH
            ac_conn_path = active_sc.path if active_sc else (all_conn_paths[0] if all_conn_paths else "/")
            ac_id = active_sc.ssid if active_sc else (active_ssid or "Wi-Fi")
            ac_uuid = active_sc.conn_uuid if active_sc else str(uuid.uuid5(UUID_NS, f"active:{active_ssid_hex}"))
            ac_props = {
                "Connection": ("o", ac_conn_path),
                "SpecificObject": ("o", active_ap_path),
                "Id": ("s", ac_id),
                "Uuid": ("s", ac_uuid),
                "Type": ("s", "802-11-wireless"),
                "Devices": ("ao", [NM_DEV_PATH]),
                "State": ("u", ac_state),
                "StateFlags": ("u", 0x10 if connected else 0),
                "Default": ("b", bool(connected and ipv4)),
                "Ip4Config": ("o", ip4_path),
                "Dhcp4Config": ("o", dhcp4_path),
                "Default6": ("b", bool(connected and ipv6)),
                "Ip6Config": ("o", ip6_path),
                "Dhcp6Config": ("o", "/"),
                "Vpn": ("b", False),
                "Master": ("o", "/"),
            }
            if not self._has_ac:
                self.register_object(NM_AC_PATH, {"org.freedesktop.NetworkManager.Connection.Active": ac_props}, emit_om_signal=True)
                self._has_ac = True
            else:
                self.set_props(NM_AC_PATH, "org.freedesktop.NetworkManager.Connection.Active", ac_props)
            if ac_state != self._last_ac_state:
                self.emit_signal(NM_AC_PATH, "org.freedesktop.NetworkManager.Connection.Active", "StateChanged", GLib.Variant("(uu)", (ac_state, 0)))
            self._last_ac_state = ac_state
        elif self._has_ac:
            if self._last_ac_state != 4:
                self.emit_signal(NM_AC_PATH, "org.freedesktop.NetworkManager.Connection.Active", "StateChanged", GLib.Variant("(uu)", (4, 0)))
            self.unregister_object(NM_AC_PATH, emit_om_signal=True)
            self._has_ac = False
            self._last_ac_state = 0

        # 4. Update Device + Device.Wireless + Device.Statistics
        self.set_props(NM_DEV_PATH, "org.freedesktop.NetworkManager.Device", {
            "Interface": ("s", iface),
            "IpInterface": ("s", iface if (connected and (ipv4 or ipv6)) else ""),
            "Ip4Address": ("u", _ip4_to_u32(ipv4) if (connected and ipv4) else 0),
            "State": ("u", dev_state),
            "StateReason": ("(uu)", (dev_state, 0)),
            "ActiveConnection": ("o", ac_path),
            "Ip4Config": ("o", ip4_path),
            "Dhcp4Config": ("o", dhcp4_path),
            "Ip6Config": ("o", ip6_path),
            "AvailableConnections": ("ao", avail_conns),
            "Ip4Connectivity": ("u", connectivity),
            "Ip6Connectivity": ("u", 4 if (connected and ipv6) else 1),
            "InterfaceFlags": ("u", 0x3 if enabled else 0),
            "HwAddress": ("s", mac),
            "PermHwAddress": ("s", mac),
        })
        if dev_state != self._last_dev_state:
            self.emit_signal(
                NM_DEV_PATH,
                "org.freedesktop.NetworkManager.Device",
                "StateChanged",
                GLib.Variant("(uuu)", (dev_state, self._last_dev_state, 0)),
            )
            self._last_dev_state = dev_state

        self.set_props(NM_DEV_PATH, "org.freedesktop.NetworkManager.Device.Wireless", {
            "HwAddress": ("s", mac),
            "PermHwAddress": ("s", mac),
            "Bitrate": ("u", max(0, link_speed) * 1000 if connected else 0),
            "AccessPoints": ("ao", ap_paths),
            "ActiveAccessPoint": ("o", active_ap_path),
            "LastScan": ("x", max(0, GLib.get_monotonic_time() // 1000)),
        })
        for ap_p in added_aps:
            self.emit_signal(NM_DEV_PATH, "org.freedesktop.NetworkManager.Device.Wireless", "AccessPointAdded", GLib.Variant("(o)", (ap_p,)))
        for ap_p in removed_aps:
            self.emit_signal(NM_DEV_PATH, "org.freedesktop.NetworkManager.Device.Wireless", "AccessPointRemoved", GLib.Variant("(o)", (ap_p,)))

        self.set_props(NM_DEV_PATH, "org.freedesktop.NetworkManager.Device.Statistics", {
            "RxBytes": ("t", rx_bytes),
            "TxBytes": ("t", tx_bytes),
        })

        # 5. Update top-level NetworkManager object
        self.set_props(NM_PATH, "org.freedesktop.NetworkManager", {
            "WirelessEnabled": ("b", enabled),
            "ActiveConnections": ("ao", [ac_path] if ac_path != "/" else []),
            "PrimaryConnection": ("o", ac_path),
            "ActivatingConnection": ("o", ac_path if connecting else "/"),
            "PrimaryConnectionType": ("s", "802-11-wireless" if ac_path != "/" else ""),
            "State": ("u", nm_state),
            "Connectivity": ("u", connectivity),
        })
        if nm_state != self._last_nm_state:
            self.emit_signal(NM_PATH, "org.freedesktop.NetworkManager", "StateChanged", GLib.Variant("(u)", (nm_state,)))
            self._last_nm_state = nm_state

    # ---- Helpers ----

    @staticmethod
    def _normalize_security(sec: str) -> str:
        s = (sec or "open").strip().lower()
        if s in ("wpa2/wpa3", "psk+sae", "psk", "wpa2", "wpa-psk", "wpa2-psk", "wpa"):
            return "wpa2"
        if s in ("sae", "wpa3", "wpa3-sae"):
            return "wpa3"
        if s in ("owe", "enhanced-open"):
            return "owe"
        if s in ("wep",):
            return "wep"
        if s in ("eap", "wpa-eap", "802-1x"):
            return "eap"
        return "open"

    @staticmethod
    def _ap_security_flags(sec: str, flags: str) -> tuple[int, int, int]:
        norm = NetworkManagerBridge._normalize_security(sec)
        fu = (flags or "").upper()
        if norm == "open":
            return 0, 0, 0
        if norm == "owe":
            return 0x1, 0, 0x888
        if norm == "wep":
            return 0x1, 0x1, 0
        if norm == "eap":
            return 0x1, 0, 0x288
        if norm == "wpa3":
            rsn = 0x588 if "PSK" in fu else 0x488
            return 0x1, 0, rsn
        # wpa2 / wpa
        wpa = 0x188 if "[WPA-" in fu else 0
        rsn = 0x188 if ("[WPA2" in fu or "[RSN" in fu or not fu) else 0
        return 0x1, wpa, rsn

    @staticmethod
    def _build_nm_settings(
        ssid: str, ssid_hex: str, security: str, iface: str, uid: str | None
    ) -> dict[str, dict[str, GLib.Variant]]:
        sec_norm = NetworkManagerBridge._normalize_security(security)
        settings: dict[str, dict[str, GLib.Variant]] = {
            "connection": {
                "id": _var("s", ssid),
                "uuid": _var("s", uid or str(uuid.uuid5(UUID_NS, f"wifi:{ssid_hex}|{sec_norm}"))),
                "type": _var("s", "802-11-wireless"),
                "autoconnect": _var("b", True),
                "interface-name": _var("s", iface),
            },
            "802-11-wireless": {
                "ssid": _var("ay", _ssid_bytes_from_hex(ssid_hex, ssid)),
                "mode": _var("s", "infrastructure"),
            },
            "ipv4": {"method": _var("s", "auto")},
            "ipv6": {"method": _var("s", "auto")},
        }
        if sec_norm == "wpa3":
            settings["802-11-wireless-security"] = {"key-mgmt": _var("s", "sae")}
        elif sec_norm == "wpa2":
            settings["802-11-wireless-security"] = {"key-mgmt": _var("s", "wpa-psk")}
        elif sec_norm == "owe":
            settings["802-11-wireless-security"] = {"key-mgmt": _var("s", "owe")}
        elif sec_norm == "wep":
            settings["802-11-wireless-security"] = {"key-mgmt": _var("s", "none"), "auth-alg": _var("s", "open")}
        elif sec_norm == "eap":
            settings["802-11-wireless-security"] = {"key-mgmt": _var("s", "wpa-eap")}
        return settings

    def _find_conn_for_active(self, ssid_hex: str, net_id: int, sec: str) -> _SavedConn | None:
        if net_id >= 0:
            for sc in self._conns_by_path.values():
                if sc.net_id == net_id:
                    return sc
        norm = self._normalize_security(sec)
        exact = self._conns_by_key.get(f"{ssid_hex}|{norm}")
        if exact is not None:
            return exact
        for sc in self._conns_by_path.values():
            if sc.ssid_hex == ssid_hex:
                return sc
        return None

    @staticmethod
    def _extract_connect_spec(
        settings_dict: dict[str, dict[str, Any]], ap_data: dict[str, Any] | None = None
    ) -> tuple[str, str, str, str]:
        """Return (ssid, ssid_hex, security, passphrase)."""
        w = settings_dict.get("802-11-wireless", {})
        c = settings_dict.get("connection", {})
        ws = settings_dict.get("802-11-wireless-security", {})

        raw_ssid = w.get("ssid")
        ssid_bytes = b""
        if isinstance(raw_ssid, (bytes, bytearray)):
            ssid_bytes = bytes(raw_ssid)
        elif isinstance(raw_ssid, list):
            ssid_bytes = bytes(int(x) & 0xFF for x in raw_ssid)
        if not ssid_bytes and ap_data:
            ssid_bytes = _ssid_bytes_from_hex(str(ap_data.get("ssidHex") or ""), str(ap_data.get("ssid") or ""))
        if not ssid_bytes and c.get("id"):
            ssid_bytes = str(c["id"]).encode("utf-8")

        ssid_hex = ssid_bytes.hex()
        ssid = _ssid_str_from_bytes(ssid_bytes)

        km = str(ws.get("key-mgmt") or "").lower()
        if km == "sae":
            sec = "wpa3"
        elif km in ("wpa-psk", "wpa-psk-sha256"):
            sec = "wpa2"
        elif km == "owe":
            sec = "owe"
        elif km in ("wpa-eap", "wpa-eap-suite-b-192"):
            sec = "eap"
        elif km == "none" and ("wep-key0" in ws or "auth-alg" in ws):
            sec = "wep"
        elif ws:
            sec = "wpa2"
        elif ap_data:
            sec = NetworkManagerBridge._normalize_security(str(ap_data.get("security") or "open"))
        else:
            sec = "open"

        passphrase = str(ws.get("psk") or ws.get("wep-key0") or "")
        return ssid, ssid_hex, sec, passphrase

    # ---- D-Bus Method & Property Implementations ----

    def _run_async(self, fn: Callable[[], Any], inv: Gio.DBusMethodInvocation, wrap: Callable[[Any], GLib.Variant | None]) -> None:
        def worker() -> None:
            try:
                res = fn()
                val = wrap(res)
                GLib.idle_add(inv.return_value, val)
            except Exception as exc:
                msg = str(exc)
                GLib.idle_add(inv.return_dbus_error, "org.freedesktop.NetworkManager.Failed", msg)

        self.executor.submit(worker)

    def _set_wireless_enabled(self, _p: str, _i: str, _prop: str, value: GLib.Variant) -> bool:
        enabled = bool(value.get_boolean())

        def job() -> None:
            self.sysctrl.call("wifi_set_enabled", {"enabled": enabled}, timeout=12.0)
            st = self.sysctrl.call("wifi_status", {}, timeout=10.0)
            GLib.idle_add(self.apply_status, st)

        self.executor.submit(job)
        return True

    def _set_stats_refresh(self, path: str, iface: str, _prop: str, value: GLib.Variant) -> bool:
        ms = int(value.get_uint32())
        self._refresh_rate_ms = ms
        self.set_props(path, iface, {"RefreshRateMs": ("u", ms)})
        if self._stats_timer_id:
            GLib.source_remove(self._stats_timer_id)
            self._stats_timer_id = 0
        if ms > 0:
            interval = max(500, min(10000, ms))
            self._stats_timer_id = GLib.timeout_add(interval, self._poll_stats_tick)
        return True

    def _poll_stats_tick(self) -> bool:
        if self._refresh_rate_ms <= 0:
            self._stats_timer_id = 0
            return False
        iface = self.get_prop_val(NM_DEV_PATH, "org.freedesktop.NetworkManager.Device", "Interface", "wlan0")
        rx, tx = self._read_iface_bytes(str(iface))
        self.set_props(NM_DEV_PATH, "org.freedesktop.NetworkManager.Device.Statistics", {
            "RxBytes": ("t", rx),
            "TxBytes": ("t", tx),
        })
        return True

    def _m_get_dev_by_iface(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        iface = params.unpack()[0]
        cur = self.get_prop_val(NM_DEV_PATH, "org.freedesktop.NetworkManager.Device", "Interface", "wlan0")
        if iface == cur or iface == "wlan0":
            inv.return_value(GLib.Variant("(o)", (NM_DEV_PATH,)))
        else:
            inv.return_dbus_error("org.freedesktop.NetworkManager.UnknownDevice", f"No device for {iface}")

    def _m_get_conn_by_uuid(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        u = params.unpack()[0]
        sc = self._conns_by_uuid.get(u)
        if sc:
            inv.return_value(GLib.Variant("(o)", (sc.path,)))
        else:
            inv.return_dbus_error("org.freedesktop.NetworkManager.Settings.InvalidConnection", f"UUID {u} not found")

    def _m_get_aps(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        inv.return_value(GLib.Variant("(ao)", (list(self._ap_ids.values()),)))

    def _m_request_scan(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        def job() -> None:
            self.sysctrl.call("wifi_scan", {}, timeout=12.0)

        self._run_async(job, inv, lambda _r: None)

    def _m_dev_disconnect(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        self._run_async(lambda: self.sysctrl.call("wifi_disconnect", {}, timeout=12.0), inv, lambda _r: None)

    def _m_deactivate_connection(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        _ac_path = params.unpack()[0]
        self._run_async(lambda: self.sysctrl.call("wifi_disconnect", {}, timeout=12.0), inv, lambda _r: None)

    def _m_dev_get_applied_connection(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        if not self._has_ac:
            inv.return_dbus_error("org.freedesktop.NetworkManager.Device.NotActive", "Device not active")
            return
        ac_conn_path = self.get_prop_val(NM_AC_PATH, "org.freedesktop.NetworkManager.Connection.Active", "Connection", "/")
        sc = self._conns_by_path.get(ac_conn_path)
        if sc is None:
            inv.return_dbus_error("org.freedesktop.NetworkManager.Device.NotActive", "No applied connection")
            return
        inv.return_value(GLib.Variant("(a{sa{sv}}t)", (sc.settings, 1)))

    def _m_conn_get_settings(self, _s: str, path: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        sc = self._conns_by_path.get(path)
        if sc is None:
            inv.return_dbus_error("org.freedesktop.NetworkManager.Settings.InvalidConnection", "Unknown connection")
            return
        inv.return_value(GLib.Variant("(a{sa{sv}})", (sc.settings,)))

    def _m_conn_get_secrets(self, _s: str, path: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        if path not in self._conns_by_path:
            inv.return_dbus_error("org.freedesktop.NetworkManager.Settings.InvalidConnection", "Unknown connection")
            return
        inv.return_value(GLib.Variant("(a{sa{sv}})", ({},)))

    def _m_conn_delete(self, _s: str, path: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        sc = self._conns_by_path.get(path)
        if sc is None:
            inv.return_dbus_error("org.freedesktop.NetworkManager.Settings.InvalidConnection", "Unknown connection")
            return
        req: dict[str, Any] = {"ssidHex": sc.ssid_hex}
        if sc.net_id >= 0:
            req["netId"] = sc.net_id

        def job() -> None:
            self.sysctrl.call("wifi_forget", req, timeout=12.0)
            st = self.sysctrl.call("wifi_status", {}, timeout=10.0)
            GLib.idle_add(self.apply_status, st)

        self._run_async(job, inv, lambda _r: None)

    def _m_agent_register(self, sender: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        ident = params.unpack()[0]
        self._register_agent(sender, ident, 0)
        inv.return_value(None)

    def _m_agent_register_caps(self, sender: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        ident, caps = params.unpack()
        self._register_agent(sender, ident, int(caps))
        inv.return_value(None)

    def _m_agent_unregister(self, sender: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        self._secret_agents = [a for a in self._secret_agents if a[0] != sender]
        inv.return_value(None)

    def _register_agent(self, sender: str, ident: str, caps: int) -> None:
        self._secret_agents = [a for a in self._secret_agents if a[0] != sender]
        self._secret_agents.append((sender, ident, caps))
        LOG.info("Registered NM SecretAgent %s (%s)", ident, sender)

    def _create_or_update_local_conn(self, settings_raw: dict[str, dict[str, Any]], ap_data: dict[str, Any] | None = None) -> tuple[_SavedConn, str]:
        ssid, ssid_hex, sec, passphrase = self._extract_connect_spec(settings_raw, ap_data)
        c_dict = settings_raw.get("connection", {})
        c_uuid = str(c_dict.get("uuid") or uuid.uuid5(UUID_NS, f"wifi:{ssid_hex}|{sec}"))
        key = f"{ssid_hex}|{sec}"
        existing = self._conns_by_key.get(key) or self._conns_by_uuid.get(c_uuid)
        iface = self.get_prop_val(NM_DEV_PATH, "org.freedesktop.NetworkManager.Device", "Interface", "wlan0")
        nm_settings = self._build_nm_settings(ssid, ssid_hex, sec, str(iface), c_uuid)
        if existing is not None:
            existing.settings = nm_settings
            self.emit_signal(existing.path, "org.freedesktop.NetworkManager.Settings.Connection", "Updated", None)
            return existing, passphrase

        c_path = f"{NM_SETTINGS_PATH}/{self._conn_next}"
        self._conn_next += 1
        sc = _SavedConn(
            path=c_path,
            conn_uuid=c_uuid,
            net_id=-1,
            ssid=ssid,
            ssid_hex=ssid_hex,
            security=sec,
            settings=nm_settings,
        )
        self._conns_by_key[key] = sc
        self._conns_by_path[c_path] = sc
        self._conns_by_uuid[c_uuid] = sc
        self.register_object(c_path, {
            "org.freedesktop.NetworkManager.Settings.Connection": {
                "Unsaved": ("b", False),
                "Flags": ("u", 0),
                "Filename": ("s", ""),
            }
        }, emit_om_signal=True)
        self.set_props(NM_SETTINGS_PATH, "org.freedesktop.NetworkManager.Settings", {
            "Connections": ("ao", list(self._conns_by_path.keys())),
        })
        self.emit_signal(NM_SETTINGS_PATH, "org.freedesktop.NetworkManager.Settings", "NewConnection", GLib.Variant("(o)", (c_path,)))
        return sc, passphrase

    def _m_add_connection(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        settings_raw = params.unpack()[0]
        sc, passphrase = self._create_or_update_local_conn(settings_raw)
        if passphrase:
            # Best effort store/connect via wifi_connect when password provided
            def job() -> str:
                self.sysctrl.call("wifi_connect", {
                    "ssidHex": sc.ssid_hex,
                    "ssid": sc.ssid,
                    "security": sc.security,
                    "passphrase": passphrase,
                }, timeout=25.0)
                return sc.path

            self._run_async(job, inv, lambda p: GLib.Variant("(o)", (p,)))
            return
        inv.return_value(GLib.Variant("(o)", (sc.path,)))

    def _m_add_connection2(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        settings_raw, _flags, _args = params.unpack()
        sc, _ = self._create_or_update_local_conn(settings_raw)
        inv.return_value(GLib.Variant("(oa{sv})", (sc.path, {})))

    def _request_secret_if_needed(
        self,
        sc: _SavedConn,
        passphrase: str,
        on_ready: Callable[[str], None],
        inv: Gio.DBusMethodInvocation,
    ) -> None:
        needs_secret = sc.security in ("wpa2", "wpa3", "wep") and not passphrase and sc.net_id < 0
        if not needs_secret or not self._secret_agents or self.conn is None:
            on_ready(passphrase)
            return

        agent_bus, _ident, _caps = self._secret_agents[-1]
        self.conn.call(
            agent_bus,
            "/org/freedesktop/NetworkManager/SecretAgent",
            "org.freedesktop.NetworkManager.SecretAgent",
            "GetSecrets",
            GLib.Variant("(a{sa{sv}}ossasu)", (
                sc.settings,
                sc.path,
                "802-11-wireless-security",
                ["psk", "wep-key0"],
                5,  # ALLOW_INTERACTION (1) | REQUEST_NEW (4)
            )),
            GLib.VariantType("(a{sa{sv}})"),
            Gio.DBusCallFlags.NONE,
            60000,
            None,
            lambda conn, res: self._on_secret_agent_reply(conn, res, on_ready, inv),
        )

    def _on_secret_agent_reply(
        self,
        conn: Gio.DBusConnection,
        res: Gio.AsyncResult,
        on_ready: Callable[[str], None],
        inv: Gio.DBusMethodInvocation,
    ) -> None:
        try:
            out = conn.call_finish(res).unpack()[0]
            ws = out.get("802-11-wireless-security", {})
            pw = str(ws.get("psk") or ws.get("wep-key0") or "")
            if not pw:
                inv.return_dbus_error("org.freedesktop.NetworkManager.SecretAgent.UserCanceled", "Empty passphrase")
                return
            on_ready(pw)
        except Exception as exc:
            inv.return_dbus_error("org.freedesktop.NetworkManager.SecretAgent.NoSecrets", str(exc))

    def _m_activate_connection(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        conn_path, _dev_path, spec_obj = params.unpack()
        sc = self._conns_by_path.get(conn_path)
        ap_data = self._ap_data.get(spec_obj) if spec_obj and spec_obj != "/" else None

        if sc is None and ap_data is not None:
            sc, _ = self._create_or_update_local_conn({}, ap_data)
        if sc is None:
            inv.return_dbus_error("org.freedesktop.NetworkManager.UnknownConnection", f"Unknown connection {conn_path}")
            return

        def proceed(pw: str) -> None:
            req: dict[str, Any] = {
                "ssidHex": sc.ssid_hex,
                "ssid": sc.ssid,
                "security": sc.security,
            }
            if sc.net_id >= 0 and not pw:
                req["netId"] = sc.net_id
            if pw:
                req["passphrase"] = pw

            def job() -> str:
                self.sysctrl.call("wifi_connect", req, timeout=30.0)
                st = self.sysctrl.call("wifi_status", {}, timeout=10.0)
                GLib.idle_add(self.apply_status, st)
                return NM_AC_PATH

            self._run_async(job, inv, lambda ac: GLib.Variant("(o)", (ac,)))

        self._request_secret_if_needed(sc, "", proceed, inv)

    def _do_add_and_activate(
        self,
        settings_raw: dict[str, dict[str, Any]],
        spec_obj: str,
        inv: Gio.DBusMethodInvocation,
        is_v2: bool,
    ) -> None:
        ap_data = self._ap_data.get(spec_obj) if spec_obj and spec_obj != "/" else None
        sc, passphrase = self._create_or_update_local_conn(settings_raw, ap_data)

        def proceed(pw: str) -> None:
            req: dict[str, Any] = {
                "ssidHex": sc.ssid_hex,
                "ssid": sc.ssid,
                "security": sc.security,
            }
            if pw:
                req["passphrase"] = pw
            elif sc.net_id >= 0:
                req["netId"] = sc.net_id

            def job() -> tuple[str, str]:
                self.sysctrl.call("wifi_connect", req, timeout=30.0)
                st = self.sysctrl.call("wifi_status", {}, timeout=10.0)
                GLib.idle_add(self.apply_status, st)
                return sc.path, NM_AC_PATH

            if is_v2:
                self._run_async(job, inv, lambda pair: GLib.Variant("(ooa{sv})", (pair[0], pair[1], {})))
            else:
                self._run_async(job, inv, lambda pair: GLib.Variant("(oo)", pair))

        self._request_secret_if_needed(sc, passphrase, proceed, inv)

    def _m_add_and_activate(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        settings_raw, _dev_path, spec_obj = params.unpack()
        self._do_add_and_activate(settings_raw, spec_obj, inv, is_v2=False)

    def _m_add_and_activate2(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        settings_raw, _dev_path, spec_obj, _opts = params.unpack()
        self._do_add_and_activate(settings_raw, spec_obj, inv, is_v2=True)


# ---------------------------------------------------------------------------
# BlueZ Bridge
# ---------------------------------------------------------------------------


def _bluez_dev_path(addr: str) -> str:
    clean = addr.strip().upper().replace(":", "_")
    return f"{BLUEZ_ADAPTER_PATH}/dev_{clean}"


def _addr_from_dev_path(path: str) -> str:
    tail = path.rsplit("/dev_", 1)[-1]
    return tail.replace("_", ":").upper()


class BluezBridge(DBusServiceBase):
    """Implements org.bluez backed by Android BluetoothController."""

    ADAPTER_UUIDS = [
        "0000110e-0000-1000-8000-00805f9b34fb",  # A/V Remote Control
        "0000110c-0000-1000-8000-00805f9b34fb",  # A/V Remote Control Target
        "0000110a-0000-1000-8000-00805f9b34fb",  # Audio Source
        "00001800-0000-1000-8000-00805f9b34fb",  # Generic Access
        "00001801-0000-1000-8000-00805f9b34fb",  # Generic Attribute
        "00001112-0000-1000-8000-00805f9b34fb",  # Headset Audio Gateway
    ]

    def __init__(self, sysctrl: SysCtrlClient, executor: ThreadPoolExecutor, rfkill: VirtualRfkillFuse | None = None):
        super().__init__("org.bluez", BLUEZ_XML, om_path="/")
        self.sysctrl = sysctrl
        self.executor = executor
        self.rfkill = rfkill
        self._dev_addrs: dict[str, str] = {}  # dev_path -> addr
        self._agents: list[tuple[str, str, str]] = []  # [(bus_name, obj_path, capability)]
        self._profiles: dict[str, tuple[str, str]] = {}
        self._power_lock = threading.Lock()
        self._pending_power: tuple[bool, float] | None = None
        self._last_power_req: tuple[bool, float] | None = None
        self._bind_handlers()

    def _bind_handlers(self) -> None:
        am = "org.bluez.AgentManager1"
        pm = "org.bluez.ProfileManager1"
        ad = "org.bluez.Adapter1"
        dv = "org.bluez.Device1"

        self.method_handlers.update({
            (am, "RegisterAgent"): self._m_register_agent,
            (am, "UnregisterAgent"): self._m_unregister_agent,
            (am, "RequestDefaultAgent"): self._m_request_default_agent,
            (pm, "RegisterProfile"): self._m_register_profile,
            (pm, "UnregisterProfile"): self._m_unregister_profile,
            (ad, "StartDiscovery"): lambda _s, _p, _a, inv: self._run_async(
                lambda: self.sysctrl.call("bt_start_discovery", {}, timeout=10.0), inv, lambda _r: None
            ),
            (ad, "SetDiscoveryFilter"): lambda _s, _p, _a, inv: inv.return_value(None),
            (ad, "StopDiscovery"): lambda _s, _p, _a, inv: self._run_async(
                lambda: self.sysctrl.call("bt_stop_discovery", {}, timeout=10.0), inv, lambda _r: None
            ),
            (ad, "RemoveDevice"): self._m_remove_device,
            (ad, "GetDiscoveryFilters"): lambda _s, _p, _a, inv: inv.return_value(
                GLib.Variant("(as)", (["UUIDs", "RSSI", "Pathloss", "Transport", "DuplicateData", "Discoverable", "Pattern"],))
            ),
            (dv, "Connect"): lambda _s, p, _a, inv: self._m_dev_action("bt_connect", p, inv),
            (dv, "Disconnect"): lambda _s, p, _a, inv: self._m_dev_action("bt_disconnect", p, inv),
            (dv, "ConnectProfile"): lambda _s, p, _a, inv: self._m_dev_action("bt_connect", p, inv),
            (dv, "DisconnectProfile"): lambda _s, p, _a, inv: self._m_dev_action("bt_disconnect", p, inv),
            (dv, "Pair"): lambda _s, p, _a, inv: self._m_dev_pair(p, inv),
            (dv, "CancelPairing"): lambda _s, p, _a, inv: self._m_dev_action("bt_cancel_pair", p, inv),
        })

        self.set_handlers.update({
            (ad, "Powered"): self._set_powered,
            (ad, "Discoverable"): self._set_discoverable,
            (ad, "DiscoverableTimeout"): self._set_disc_timeout,
            (ad, "Pairable"): lambda *_a: True,
            (ad, "PairableTimeout"): lambda *_a: True,
            (ad, "Alias"): self._set_adapter_alias,
            (dv, "Alias"): self._set_dev_alias,
            (dv, "Trusted"): self._set_dev_trusted,
            (dv, "Blocked"): lambda *_a: True,
            (dv, "WakeAllowed"): lambda *_a: True,
        })

    def init_objects(self) -> None:
        self.register_object("/", {
            "org.freedesktop.DBus.ObjectManager": {},
        }, emit_om_signal=False)
        self.register_object(BLUEZ_ROOT, {
            "org.bluez.AgentManager1": {},
            "org.bluez.ProfileManager1": {},
        }, emit_om_signal=True)
        self.register_object(BLUEZ_ADAPTER_PATH, {
            "org.bluez.Adapter1": {
                "Address": ("s", "00:00:00:00:00:00"),
                "AddressType": ("s", "public"),
                "Name": ("s", "Xiaomi Pad"),
                "Alias": ("s", "Xiaomi Pad"),
                "Class": ("u", 0x5A0114),
                "Powered": ("b", False),
                "PowerState": ("s", "off"),
                "Discoverable": ("b", False),
                "DiscoverableTimeout": ("u", 120),
                "Pairable": ("b", True),
                "PairableTimeout": ("u", 0),
                "Discovering": ("b", False),
                "UUIDs": ("as", self.ADAPTER_UUIDS),
                "Modalias": ("s", "usb:v1D6Bp0246d0548"),
            },
            "org.bluez.GattManager1": {},
            "org.bluez.LEAdvertisingManager1": {
                "ActiveInstances": ("y", 0),
                "SupportedInstances": ("y", 4),
                "SupportedIncludes": ("as", ["tx-power", "appearance", "local-name"]),
                "SupportedCapabilities": ("a{sv}", {}),
            },
            "org.bluez.Media1": {},
        }, emit_om_signal=True)

    def apply_status(self, st: dict[str, Any]) -> None:
        powered = bool(st.get("powered", False))
        raw_state = st.get("state")
        state_str = str(raw_state or "").upper()
        if powered:
            power_state = "on"
        elif raw_state == 11 or "TURNING_ON" in state_str:
            power_state = "off-enabling"
        elif raw_state == 13 or "TURNING_OFF" in state_str:
            power_state = "on-disabling"
        else:
            power_state = "off"
        addr = str(st.get("address") or "00:00:00:00:00:00").upper()
        name = str(st.get("name") or "Xiaomi Pad")
        alias = str(st.get("alias") or name)
        discoverable = bool(st.get("discoverable", False))
        disc_timeout = int(st.get("discoverableTimeout") or 120)
        pairable = bool(st.get("pairable", powered))
        discovering = bool(st.get("discovering", False))

        if self.rfkill is not None and st.get("available", True):
            desired_soft: bool | None = None
            now = time.monotonic()
            with self._power_lock:
                if self._pending_power is not None:
                    desired, deadline = self._pending_power
                    settled = (desired and powered) or (not desired and not powered and power_state == "off")
                    if settled or now >= deadline:
                        self._pending_power = None
                    else:
                        desired_soft = not desired
            if desired_soft is None:
                desired_soft = not powered
            self.rfkill.set_soft(desired_soft)

        self.set_props(BLUEZ_ADAPTER_PATH, "org.bluez.Adapter1", {
            "Address": ("s", addr),
            "Name": ("s", name),
            "Alias": ("s", alias),
            "Powered": ("b", powered),
            "PowerState": ("s", power_state),
            "Discoverable": ("b", discoverable),
            "DiscoverableTimeout": ("u", max(0, disc_timeout)),
            "Pairable": ("b", pairable),
            "Discovering": ("b", discovering),
        })

        wanted_paths: set[str] = set()
        for dev in st.get("devices") or []:
            d_addr = str(dev.get("address") or "").upper()
            if not d_addr:
                continue
            d_path = _bluez_dev_path(d_addr)
            wanted_paths.add(d_path)
            self._dev_addrs[d_path] = d_addr

            d_name = str(dev.get("name") or dev.get("alias") or d_addr)
            d_alias = str(dev.get("alias") or d_name)
            addr_type = str(dev.get("addrType") or "public").lower()
            if addr_type not in ("public", "random"):
                addr_type = "public"
            bt_class = int(dev.get("btClass") or 0)
            appearance = int(dev.get("appearance") or 0) & 0xFFFF
            icon = str(dev.get("icon") or self._derive_icon(bt_class, appearance))
            paired = bool(dev.get("paired", False))
            bonded = bool(dev.get("bonded", paired))
            trusted = bool(dev.get("trusted", paired))
            connected = bool(dev.get("connected", False))
            rssi = max(-128, min(127, int(dev.get("rssi") or 0)))
            uuids = [str(u) for u in (dev.get("uuids") or []) if u]
            battery = int(dev.get("battery") if dev.get("battery") is not None else -1)

            ifaces: dict[str, dict[str, tuple[str, Any]]] = {
                "org.bluez.Device1": {
                    "Address": ("s", d_addr),
                    "AddressType": ("s", addr_type),
                    "Name": ("s", d_name),
                    "Alias": ("s", d_alias),
                    "Class": ("u", max(0, bt_class)),
                    "Appearance": ("q", appearance),
                    "Icon": ("s", icon),
                    "Paired": ("b", paired),
                    "Bonded": ("b", bonded),
                    "Trusted": ("b", trusted),
                    "Blocked": ("b", False),
                    "WakeAllowed": ("b", True),
                    "LegacyPairing": ("b", False),
                    "RSSI": ("n", rssi),
                    "Connected": ("b", connected),
                    "UUIDs": ("as", uuids),
                    "Adapter": ("o", BLUEZ_ADAPTER_PATH),
                    "ServicesResolved": ("b", paired or connected),
                    "Modalias": ("s", ""),
                }
            }
            if 0 <= battery <= 100:
                ifaces["org.bluez.Battery1"] = {"Percentage": ("y", battery)}

            self.update_object_interfaces(d_path, ifaces)

        for d_path in list(self._dev_addrs.keys()):
            if d_path not in wanted_paths:
                self._dev_addrs.pop(d_path, None)
                self.unregister_object(d_path, emit_om_signal=True)

    @staticmethod
    def _derive_icon(bt_class: int, appearance: int) -> str:
        if appearance:
            if appearance == 961 or (appearance >> 6) == 15 and (appearance & 0x3F) == 1:
                return "input-keyboard"
            if appearance == 962 or (appearance >> 6) == 15 and (appearance & 0x3F) == 2:
                return "input-mouse"
            if appearance in (963, 964):
                return "input-gaming"
            if 0x0400 <= appearance < 0x0480:
                return "audio-headphones"
        major = (bt_class >> 8) & 0x1F
        minor = (bt_class >> 2) & 0x3F
        if major == 0x05:  # Peripheral
            if minor & 0x10 and minor & 0x20:
                return "input-keyboard"
            if minor & 0x10:
                return "input-keyboard"
            if minor & 0x20:
                return "input-mouse"
            if (minor & 0x0F) in (1, 2):
                return "input-gaming"
            return "input-keyboard"
        if major == 0x04:  # Audio/Video
            if minor in (1, 2):
                return "audio-headset"
            if minor in (6, 8, 9, 10):
                return "audio-headphones"
            return "audio-card"
        if major == 0x02:
            return "phone"
        if major == 0x01:
            return "computer"
        return "bluetooth"

    def _run_async(self, fn: Callable[[], Any], inv: Gio.DBusMethodInvocation, wrap: Callable[[Any], GLib.Variant | None]) -> None:
        def worker() -> None:
            try:
                res = fn()
                val = wrap(res)
                GLib.idle_add(inv.return_value, val)
            except Exception as exc:
                GLib.idle_add(inv.return_dbus_error, "org.bluez.Error.Failed", str(exc))

        self.executor.submit(worker)

    def _m_register_agent(self, sender: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        agent_path, cap = params.unpack()
        self._agents = [a for a in self._agents if not (a[0] == sender and a[1] == agent_path)]
        self._agents.append((sender, agent_path, cap))
        LOG.info("Registered BlueZ Agent1 %s%s (%s)", sender, agent_path, cap)
        inv.return_value(None)

    def _m_unregister_agent(self, sender: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        agent_path = params.unpack()[0]
        self._agents = [a for a in self._agents if not (a[0] == sender and a[1] == agent_path)]
        inv.return_value(None)

    def _m_request_default_agent(self, sender: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        agent_path = params.unpack()[0]
        for i, a in enumerate(self._agents):
            if a[0] == sender and a[1] == agent_path:
                self._agents.append(self._agents.pop(i))
                break
        inv.return_value(None)

    def _m_register_profile(self, sender: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        prof_path, uuid_str, _opts = params.unpack()
        self._profiles[prof_path] = (sender, uuid_str)
        inv.return_value(None)

    def _m_unregister_profile(self, _sender: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        prof_path = params.unpack()[0]
        self._profiles.pop(prof_path, None)
        inv.return_value(None)

    def _m_remove_device(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        dev_path = params.unpack()[0]
        addr = self._dev_addrs.get(dev_path) or _addr_from_dev_path(dev_path)

        def job() -> None:
            self.sysctrl.call("bt_remove", {"address": addr}, timeout=12.0)
            st = self.sysctrl.call("bt_status", {}, timeout=10.0)
            GLib.idle_add(self.apply_status, st)

        self._run_async(job, inv, lambda _r: None)

    def _m_dev_action(self, method: str, path: str, inv: Gio.DBusMethodInvocation) -> None:
        addr = self._dev_addrs.get(path) or _addr_from_dev_path(path)

        def job() -> None:
            self.sysctrl.call(method, {"address": addr}, timeout=20.0)
            st = self.sysctrl.call("bt_status", {}, timeout=10.0)
            GLib.idle_add(self.apply_status, st)

        self._run_async(job, inv, lambda _r: None)

    def _m_dev_pair(self, path: str, inv: Gio.DBusMethodInvocation) -> None:
        addr = self._dev_addrs.get(path) or _addr_from_dev_path(path)

        def job() -> None:
            self.sysctrl.call("bt_pair", {"address": addr}, timeout=30.0)
            st = self.sysctrl.call("bt_status", {}, timeout=10.0)
            GLib.idle_add(self.apply_status, st)

        self._run_async(job, inv, lambda _r: None)

    def request_power(self, powered: bool, *, sync_rfkill: bool = True) -> None:
        now = time.monotonic()
        coalesced = False
        with self._power_lock:
            self._pending_power = (powered, now + 5.0)
            if self._last_power_req is not None:
                prev_val, prev_ts = self._last_power_req
                if prev_val == powered and (now - prev_ts) < 0.8:
                    coalesced = True
            if not coalesced:
                self._last_power_req = (powered, now)

        if sync_rfkill and self.rfkill is not None:
            self.rfkill.set_soft(not powered)
        if coalesced:
            return

        def job() -> None:
            try:
                self.sysctrl.call("bt_set_powered", {"powered": powered}, timeout=15.0)
                st = self.sysctrl.call("bt_status", {}, timeout=10.0)
                GLib.idle_add(self.apply_status, st)
            except Exception as exc:
                LOG.warning("bt_set_powered(%s) failed: %s", powered, exc)
                with self._power_lock:
                    self._pending_power = None

        self.executor.submit(job)

    def _set_powered(self, _p: str, _i: str, _prop: str, value: GLib.Variant) -> bool:
        self.request_power(bool(value.get_boolean()), sync_rfkill=True)
        return True

    def _set_discoverable(self, _p: str, _i: str, _prop: str, value: GLib.Variant) -> bool:
        disc = bool(value.get_boolean())
        timeout = int(self.get_prop_val(BLUEZ_ADAPTER_PATH, "org.bluez.Adapter1", "DiscoverableTimeout", 120))

        def job() -> None:
            self.sysctrl.call("bt_set_discoverable", {"discoverable": disc, "timeoutSec": timeout}, timeout=10.0)
            st = self.sysctrl.call("bt_status", {}, timeout=10.0)
            GLib.idle_add(self.apply_status, st)

        self.executor.submit(job)
        return True

    def _set_disc_timeout(self, path: str, iface: str, _prop: str, value: GLib.Variant) -> bool:
        sec = int(value.get_uint32())
        self.set_props(path, iface, {"DiscoverableTimeout": ("u", sec)})
        return True

    def _set_adapter_alias(self, _p: str, _i: str, _prop: str, value: GLib.Variant) -> bool:
        alias = str(value.get_string())

        def job() -> None:
            self.sysctrl.call("bt_set_name", {"name": alias}, timeout=10.0)
            st = self.sysctrl.call("bt_status", {}, timeout=10.0)
            GLib.idle_add(self.apply_status, st)

        self.executor.submit(job)
        return True

    def _set_dev_alias(self, path: str, _i: str, _prop: str, value: GLib.Variant) -> bool:
        alias = str(value.get_string())
        addr = self._dev_addrs.get(path) or _addr_from_dev_path(path)

        def job() -> None:
            self.sysctrl.call("bt_set_alias", {"address": addr, "alias": alias}, timeout=10.0)
            st = self.sysctrl.call("bt_status", {}, timeout=10.0)
            GLib.idle_add(self.apply_status, st)

        self.executor.submit(job)
        return True

    def _set_dev_trusted(self, path: str, _i: str, _prop: str, value: GLib.Variant) -> bool:
        trusted = bool(value.get_boolean())
        addr = self._dev_addrs.get(path) or _addr_from_dev_path(path)

        def job() -> None:
            self.sysctrl.call("bt_set_trusted", {"address": addr, "trusted": trusted}, timeout=10.0)
            st = self.sysctrl.call("bt_status", {}, timeout=10.0)
            GLib.idle_add(self.apply_status, st)

        self.executor.submit(job)
        return True


# ---------------------------------------------------------------------------
# systemd-localed / hostnamed / timedated Bridges
# ---------------------------------------------------------------------------


def _read_kv_file(path: str) -> dict[str, str]:
    out: dict[str, str] = {}
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                s = line.strip()
                if not s or s.startswith("#") or "=" not in s:
                    continue
                k, v = s.split("=", 1)
                out[k.strip()] = v.strip().strip('"').strip("'")
    except OSError:
        pass
    return out


class Locale1Bridge(DBusServiceBase):
    PATH = "/org/freedesktop/locale1"
    IFACE = "org.freedesktop.locale1"

    def __init__(self) -> None:
        super().__init__("org.freedesktop.locale1", LOCALE1_XML)
        self.method_handlers.update({
            (self.IFACE, "SetLocale"): self._m_set_locale,
            (self.IFACE, "SetVConsoleKeyboard"): self._m_set_vconsole,
            (self.IFACE, "SetX11Keyboard"): self._m_set_x11,
        })

    def init_objects(self) -> None:
        loc_kv = _read_kv_file("/etc/default/locale")
        loc_list = [f"{k}={v}" for k, v in loc_kv.items()] or ["LANG=C.UTF-8"]
        kbd_kv = _read_kv_file("/etc/default/keyboard")
        vc_kv = _read_kv_file("/etc/vconsole.conf")
        self.register_object(self.PATH, {
            self.IFACE: {
                "Locale": ("as", loc_list),
                "X11Layout": ("s", kbd_kv.get("XKBLAYOUT", "us")),
                "X11Model": ("s", kbd_kv.get("XKBMODEL", "pc105")),
                "X11Variant": ("s", kbd_kv.get("XKBVARIANT", "")),
                "X11Options": ("s", kbd_kv.get("XKBOPTIONS", "")),
                "VConsoleKeymap": ("s", vc_kv.get("KEYMAP", "us")),
                "VConsoleKeymapToggle": ("s", vc_kv.get("KEYMAP_TOGGLE", "")),
            }
        }, emit_om_signal=False)

    def _m_set_locale(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        loc_list, _interactive = params.unpack()
        clean = [str(x).strip() for x in loc_list if "=" in str(x)]
        if clean:
            try:
                with open("/etc/default/locale", "w", encoding="utf-8") as f:
                    for item in clean:
                        k, v = item.split("=", 1)
                        f.write(f'{k}="{v}"\n')
            except OSError as exc:
                inv.return_dbus_error("org.freedesktop.locale1.Failed", str(exc))
                return
            self.set_props(self.PATH, self.IFACE, {"Locale": ("as", clean)})
        inv.return_value(None)

    def _m_set_vconsole(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        keymap, toggle, _convert, _interactive = params.unpack()
        try:
            with open("/etc/vconsole.conf", "w", encoding="utf-8") as f:
                f.write(f"KEYMAP={keymap}\n")
                if toggle:
                    f.write(f"KEYMAP_TOGGLE={toggle}\n")
        except OSError as exc:
            inv.return_dbus_error("org.freedesktop.locale1.Failed", str(exc))
            return
        self.set_props(self.PATH, self.IFACE, {
            "VConsoleKeymap": ("s", keymap),
            "VConsoleKeymapToggle": ("s", toggle),
        })
        inv.return_value(None)

    def _m_set_x11(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        layout, model, variant, options, _convert, _interactive = params.unpack()
        try:
            with open("/etc/default/keyboard", "w", encoding="utf-8") as f:
                f.write(f'XKBMODEL="{model}"\n')
                f.write(f'XKBLAYOUT="{layout}"\n')
                f.write(f'XKBVARIANT="{variant}"\n')
                f.write(f'XKBOPTIONS="{options}"\n')
                f.write('BACKSPACE="guess"\n')
        except OSError as exc:
            inv.return_dbus_error("org.freedesktop.locale1.Failed", str(exc))
            return
        self.set_props(self.PATH, self.IFACE, {
            "X11Layout": ("s", layout),
            "X11Model": ("s", model),
            "X11Variant": ("s", variant),
            "X11Options": ("s", options),
        })
        inv.return_value(None)


class Hostname1Bridge(DBusServiceBase):
    PATH = "/org/freedesktop/hostname1"
    IFACE = "org.freedesktop.hostname1"

    def __init__(self) -> None:
        super().__init__("org.freedesktop.hostname1", HOSTNAME1_XML)
        self.method_handlers.update({
            (self.IFACE, "SetHostname"): self._m_set_static_or_transient,
            (self.IFACE, "SetStaticHostname"): self._m_set_static_hostname,
            (self.IFACE, "SetPrettyHostname"): lambda _s, _p, a, inv: self._set_prop_reply("PrettyHostname", "s", a.unpack()[0], inv),
            (self.IFACE, "SetIconName"): lambda _s, _p, a, inv: self._set_prop_reply("IconName", "s", a.unpack()[0], inv),
            (self.IFACE, "SetChassis"): lambda _s, _p, a, inv: self._set_prop_reply("Chassis", "s", a.unpack()[0], inv),
            (self.IFACE, "SetDeployment"): lambda _s, _p, a, inv: self._set_prop_reply("Deployment", "s", a.unpack()[0], inv),
            (self.IFACE, "SetLocation"): lambda _s, _p, a, inv: self._set_prop_reply("Location", "s", a.unpack()[0], inv),
            (self.IFACE, "GetProductUUID"): self._m_get_product_uuid,
            (self.IFACE, "GetHardwareSerial"): lambda _s, _p, _a, inv: inv.return_value(GLib.Variant("(s)", ("",))),
            (self.IFACE, "Describe"): self._m_describe,
        })

    def init_objects(self) -> None:
        uname = os.uname()
        osr = _read_kv_file("/etc/os-release")
        static_hn = ""
        try:
            with open("/etc/hostname", encoding="utf-8") as f:
                static_hn = f.read().strip()
        except OSError:
            pass
        cur_hn = static_hn or uname.nodename or "sheng"
        mid = b""
        try:
            with open("/etc/machine-id", encoding="utf-8") as f:
                hex_id = f.read().strip()
                if len(hex_id) == 32:
                    mid = bytes.fromhex(hex_id)
        except (OSError, ValueError):
            pass

        self.register_object(self.PATH, {
            self.IFACE: {
                "Hostname": ("s", cur_hn),
                "StaticHostname": ("s", static_hn),
                "PrettyHostname": ("s", "Xiaomi Pad 6S Pro"),
                "DefaultHostname": ("s", "sheng"),
                "HostnameSource": ("s", "static" if static_hn else "default"),
                "IconName": ("s", "computer-tablet"),
                "Chassis": ("s", "tablet"),
                "Deployment": ("s", "desktop"),
                "Location": ("s", ""),
                "KernelName": ("s", uname.sysname),
                "KernelRelease": ("s", uname.release),
                "KernelVersion": ("s", uname.version),
                "OperatingSystemPrettyName": ("s", osr.get("PRETTY_NAME", "Debian GNU/Linux 13 (trixie)")),
                "OperatingSystemCPEName": ("s", osr.get("CPE_NAME", "")),
                "OperatingSystemSupportEnd": ("t", 0),
                "HomeURL": ("s", osr.get("HOME_URL", "https://www.debian.org/")),
                "HardwareVendor": ("s", "Xiaomi"),
                "HardwareModel": ("s", "Xiaomi Pad 6S Pro 12.4"),
                "FirmwareVersion": ("s", ""),
                "FirmwareVendor": ("s", ""),
                "FirmwareDate": ("t", 0),
                "MachineID": ("ay", mid),
            }
        }, emit_om_signal=False)

    def _set_prop_reply(self, prop: str, sig: str, val: str, inv: Gio.DBusMethodInvocation) -> None:
        self.set_props(self.PATH, self.IFACE, {prop: (sig, val)})
        inv.return_value(None)

    def _m_set_static_or_transient(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        hn = str(params.unpack()[0]).strip()
        if not hn:
            inv.return_dbus_error("org.freedesktop.hostname1.Failed", "Empty hostname")
            return
        try:
            socket.sethostname(hn)
        except OSError:
            pass
        self.set_props(self.PATH, self.IFACE, {"Hostname": ("s", hn)})
        inv.return_value(None)

    def _m_set_static_hostname(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        hn = str(params.unpack()[0]).strip()
        try:
            with open("/etc/hostname", "w", encoding="utf-8") as f:
                f.write((hn + "\n") if hn else "")
            if hn:
                try:
                    socket.sethostname(hn)
                except OSError:
                    pass
        except OSError as exc:
            inv.return_dbus_error("org.freedesktop.hostname1.Failed", str(exc))
            return
        self.set_props(self.PATH, self.IFACE, {
            "StaticHostname": ("s", hn),
            "Hostname": ("s", hn or "sheng"),
            "HostnameSource": ("s", "static" if hn else "default"),
        })
        inv.return_value(None)

    def _m_get_product_uuid(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        mid = self.get_prop_val(self.PATH, self.IFACE, "MachineID", b"\x00" * 16)
        inv.return_value(GLib.Variant("(ay)", (mid if len(mid) == 16 else b"\x00" * 16,)))

    def _m_describe(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        desc = {
            "Hostname": self.get_prop_val(self.PATH, self.IFACE, "Hostname", "sheng"),
            "StaticHostname": self.get_prop_val(self.PATH, self.IFACE, "StaticHostname", ""),
            "PrettyHostname": self.get_prop_val(self.PATH, self.IFACE, "PrettyHostname", ""),
            "Chassis": self.get_prop_val(self.PATH, self.IFACE, "Chassis", "tablet"),
            "OperatingSystemPrettyName": self.get_prop_val(self.PATH, self.IFACE, "OperatingSystemPrettyName", ""),
            "HardwareVendor": "Xiaomi",
            "HardwareModel": "Xiaomi Pad 6S Pro 12.4",
        }
        inv.return_value(GLib.Variant("(s)", (json.dumps(desc),)))


class Timedate1Bridge(DBusServiceBase):
    PATH = "/org/freedesktop/timedate1"
    IFACE = "org.freedesktop.timedate1"

    def __init__(self) -> None:
        super().__init__("org.freedesktop.timedate1", TIMEDATE1_XML)
        self.method_handlers.update({
            (self.IFACE, "SetTime"): lambda _s, _p, _a, inv: inv.return_value(None),
            (self.IFACE, "SetTimezone"): self._m_set_timezone,
            (self.IFACE, "SetLocalRTC"): lambda _s, _p, _a, inv: inv.return_value(None),
            (self.IFACE, "SetNTP"): lambda _s, _p, _a, inv: inv.return_value(None),
            (self.IFACE, "ListTimezones"): self._m_list_timezones,
        })
        self.dynamic_getters[(self.IFACE, "TimeUSec")] = lambda *_a: GLib.Variant("t", int(time.time() * 1_000_000))
        self.dynamic_getters[(self.IFACE, "RTCTimeUSec")] = lambda *_a: GLib.Variant("t", int(time.time() * 1_000_000))

    @staticmethod
    def _read_current_timezone() -> str:
        try:
            with open("/etc/timezone", encoding="utf-8") as f:
                tz = f.read().strip()
                if tz and os.path.exists(f"/usr/share/zoneinfo/{tz}"):
                    return tz
        except OSError:
            pass
        try:
            target = os.path.realpath("/etc/localtime")
            prefix = "/usr/share/zoneinfo/"
            if target.startswith(prefix):
                return target[len(prefix):]
        except OSError:
            pass
        return "UTC"

    def init_objects(self) -> None:
        tz = self._read_current_timezone()
        now_us = int(time.time() * 1_000_000)
        self.register_object(self.PATH, {
            self.IFACE: {
                "Timezone": ("s", tz),
                "LocalRTC": ("b", False),
                "CanNTP": ("b", False),
                "NTP": ("b", False),
                "NTPSynchronized": ("b", True),
                "TimeUSec": ("t", now_us),
                "RTCTimeUSec": ("t", now_us),
            }
        }, emit_om_signal=False)

    def _m_set_timezone(self, _s: str, _p: str, params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        tz, _interactive = params.unpack()
        tz = str(tz).strip()
        zone_file = f"/usr/share/zoneinfo/{tz}"
        if not tz or ".." in tz or not os.path.isfile(zone_file):
            inv.return_dbus_error("org.freedesktop.timedate1.InvalidTimezone", f"Invalid timezone: {tz}")
            return
        try:
            with open("/etc/timezone", "w", encoding="utf-8") as f:
                f.write(tz + "\n")
            tmp_link = "/etc/localtime.tmp"
            try:
                os.unlink(tmp_link)
            except OSError:
                pass
            os.symlink(zone_file, tmp_link)
            os.replace(tmp_link, "/etc/localtime")
        except OSError as exc:
            inv.return_dbus_error("org.freedesktop.timedate1.Failed", str(exc))
            return
        self.set_props(self.PATH, self.IFACE, {"Timezone": ("s", tz)})
        inv.return_value(None)

    def _m_list_timezones(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        zones: list[str] = []
        base = "/usr/share/zoneinfo"
        skip_prefixes = ("posix/", "right/", "Etc/")
        if os.path.isdir(base):
            for root, _dirs, files in os.walk(base):
                rel_dir = os.path.relpath(root, base)
                if rel_dir == ".":
                    rel_dir = ""
                elif rel_dir.startswith(("posix", "right")):
                    continue
                for fn in files:
                    if fn.endswith((".tab", ".list")) or fn in ("leapseconds", "tzdata.zi", "localtime", "posixrules"):
                        continue
                    rel = f"{rel_dir}/{fn}" if rel_dir else fn
                    if "/" in rel and not rel.startswith(skip_prefixes):
                        zones.append(rel)
        zones.sort()
        inv.return_value(GLib.Variant("(as)", (zones or ["UTC"],)))


class DesktopBridge(DBusServiceBase):
    PATH = "/org/xiaomi/Sheng/Desktop"
    IFACE = "org.xiaomi.Sheng.Desktop"

    def __init__(self, sysctrl: SysCtrlClient, executor: ThreadPoolExecutor) -> None:
        super().__init__("org.xiaomi.Sheng.Desktop", DESKTOP_XML)
        self.sysctrl = sysctrl
        self.executor = executor
        self.method_handlers.update({
            (self.IFACE, "Restart"): self._m_restart,
            (self.IFACE, "RestartPlasma"): self._m_restart_plasma,
            (self.IFACE, "Stop"): self._m_stop,
            (self.IFACE, "Status"): self._m_status,
        })

    @staticmethod
    def _read_backend() -> str:
        try:
            with open("/etc/sheng-desktop-backend", encoding="utf-8") as f:
                val = f.read().strip()
                if val:
                    return val
        except OSError:
            pass
        return "wayland-hwc"

    def init_objects(self) -> None:
        self.register_object(self.PATH, {
            self.IFACE: {
                "State": ("s", "running"),
                "Backend": ("s", self._read_backend()),
            }
        }, emit_om_signal=False)

    def _run_desktop_action(
        self,
        method: str,
        label: str,
        inv: Gio.DBusMethodInvocation,
        timeout: float,
    ) -> None:
        def worker() -> None:
            try:
                GLib.idle_add(self.set_props, self.PATH, self.IFACE, {"State": ("s", "restarting")})
                res = self.sysctrl.call(method, {}, timeout=timeout)
                ok = bool(res.get("ok", False))
                msg = str(res.get("output") or res.get("error") or ("restarted" if ok else f"{label} failed"))
                GLib.idle_add(self.set_props, self.PATH, self.IFACE, {"State": ("s", "running" if ok else "error")})
                GLib.idle_add(inv.return_value, GLib.Variant("(bs)", (ok, msg)))
            except Exception as exc:
                LOG.warning("%s failed: %s", label, exc)
                GLib.idle_add(self.set_props, self.PATH, self.IFACE, {"State": ("s", "error")})
                GLib.idle_add(inv.return_value, GLib.Variant("(bs)", (False, str(exc))))

        self.executor.submit(worker)

    def _m_restart(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        self._run_desktop_action("restart_desktop", "Desktop.Restart", inv, timeout=45.0)

    def _m_restart_plasma(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        self._run_desktop_action("restart_plasma", "Desktop.RestartPlasma", inv, timeout=30.0)

    def _m_stop(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        self.set_props(self.PATH, self.IFACE, {"State": ("s", "stopping")})
        inv.return_value(GLib.Variant("(bs)", (True, "stopping")))

        def worker() -> None:
            time.sleep(0.15)
            try:
                self.sysctrl.call("stop_linux", {}, timeout=30.0)
            except Exception as exc:
                LOG.warning("Desktop.Stop sysctrl stop_linux failed: %s", exc)

        self.executor.submit(worker)

    def _m_status(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        def worker() -> None:
            try:
                res = self.sysctrl.call("linux_status", {}, timeout=12.0)
                status_obj = res.get("status") if isinstance(res.get("status"), dict) else res
                if isinstance(status_obj, dict):
                    backend = str(status_obj.get("backend", self._read_backend()))
                    running = bool(status_obj.get("running", res.get("ok", False)))
                    GLib.idle_add(self.set_props, self.PATH, self.IFACE, {
                        "State": ("s", "running" if running else "stopped"),
                        "Backend": ("s", backend),
                    })
                GLib.idle_add(inv.return_value, GLib.Variant("(s)", (json.dumps(status_obj),)))
            except Exception as exc:
                LOG.warning("Desktop.Status failed: %s", exc)
                GLib.idle_add(inv.return_dbus_error, "org.xiaomi.Sheng.Desktop.Failed", str(exc))

        self.executor.submit(worker)


class Login1Bridge(DBusServiceBase):
    """Minimal org.freedesktop.login1.Manager bridge for KDE Plasma Shutdown/Restart."""

    PATH = "/org/freedesktop/login1"
    IFACE = "org.freedesktop.login1.Manager"

    def __init__(self, sysctrl: SysCtrlClient, executor: ThreadPoolExecutor) -> None:
        super().__init__("org.freedesktop.login1", LOGIN1_XML)
        self.sysctrl = sysctrl
        self.executor = executor
        self.method_handlers.update({
            (self.IFACE, "PowerOff"): self._m_poweroff,
            (self.IFACE, "PowerOffWithFlags"): self._m_poweroff,
            (self.IFACE, "Halt"): self._m_poweroff,
            (self.IFACE, "HaltWithFlags"): self._m_poweroff,
            (self.IFACE, "Reboot"): self._m_reboot,
            (self.IFACE, "RebootWithFlags"): self._m_reboot,
            (self.IFACE, "CanPowerOff"): self._m_yes,
            (self.IFACE, "CanReboot"): self._m_yes,
            (self.IFACE, "CanHalt"): self._m_yes,
            (self.IFACE, "CanSuspend"): self._m_no,
            (self.IFACE, "CanHibernate"): self._m_no,
            (self.IFACE, "CanHybridSleep"): self._m_no,
            (self.IFACE, "CanSuspendThenHibernate"): self._m_no,
            (self.IFACE, "CanRebootToFirmwareSetup"): self._m_no,
            (self.IFACE, "CanRebootToBootLoaderMenu"): self._m_no,
            (self.IFACE, "CanRebootToBootLoaderEntry"): self._m_no,
            (self.IFACE, "Inhibit"): self._m_inhibit,
            (self.IFACE, "ListInhibitors"): self._m_list_inhibitors,
        })

    def init_objects(self) -> None:
        self.register_object(self.PATH, {
            self.IFACE: {
                "PreparingForShutdown": ("b", False),
                "PreparingForSleep": ("b", False),
                "BlockInhibited": ("s", ""),
                "DelayInhibited": ("s", ""),
                "Docked": ("b", False),
                "LidClosed": ("b", False),
                "OnExternalPower": ("b", False),
            }
        }, emit_om_signal=False)

    def _m_yes(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        inv.return_value(GLib.Variant("(s)", ("yes",)))

    def _m_no(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        inv.return_value(GLib.Variant("(s)", ("no",)))

    def _m_list_inhibitors(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        inv.return_value(GLib.Variant("(a(ssssuu))", ([],)))

    def _m_inhibit(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        rfd, wfd = os.pipe()
        try:
            fd_list = Gio.UnixFDList()
            idx = fd_list.append(rfd)
            os.close(rfd)
            os.close(wfd)
            inv.return_value_with_unix_fd_list(GLib.Variant("(h)", (idx,)), fd_list)
        except Exception as exc:
            for fd in (rfd, wfd):
                try:
                    os.close(fd)
                except OSError:
                    pass
            inv.return_dbus_error("org.freedesktop.login1.Failed", str(exc))

    def _trigger_async(self, rpc_method: str, label: str, inv: Gio.DBusMethodInvocation, timeout: float) -> None:
        LOG.info("login1.%s requested -> scheduling sysctrl %s", label, rpc_method)
        self.set_props(self.PATH, self.IFACE, {"PreparingForShutdown": ("b", True)})
        self.emit_signal(self.PATH, self.IFACE, "PrepareForShutdown", GLib.Variant("(b)", (True,)))
        inv.return_value(None)

        def worker() -> None:
            time.sleep(0.15)
            try:
                self.sysctrl.call(rpc_method, {}, timeout=timeout)
            except Exception as exc:
                LOG.warning("login1.%s (%s) failed: %s", label, rpc_method, exc)

        self.executor.submit(worker)

    def _m_poweroff(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        self._trigger_async("stop_linux", "PowerOff", inv, timeout=30.0)

    def _m_reboot(self, _s: str, _p: str, _params: GLib.Variant, inv: Gio.DBusMethodInvocation) -> None:
        self._trigger_async("restart_desktop", "Reboot", inv, timeout=45.0)


# ---------------------------------------------------------------------------
# Main Supervisor & Event Coordinator
# ---------------------------------------------------------------------------


class BridgeRunner:
    def __init__(self, sock_path: str):
        self.executor = ThreadPoolExecutor(max_workers=8, thread_name_prefix="dbus-rpc")
        self.sysctrl = SysCtrlClient(sock_path, self._on_sysctrl_event, self._on_sysctrl_connect)
        self._fuse_rfkill_enabled = os.environ.get("SHENG_ENABLE_FUSE_RFKILL", "0") == "1"
        self.rfkill: VirtualRfkillFuse | None = (
            VirtualRfkillFuse(self._on_rfkill_blocked) if self._fuse_rfkill_enabled else None
        )
        self.nm = NetworkManagerBridge(self.sysctrl, self.executor)
        self.bluez = BluezBridge(self.sysctrl, self.executor, self.rfkill)
        self.locale1 = Locale1Bridge()
        self.hostname1 = Hostname1Bridge()
        self.timedate1 = Timedate1Bridge()
        self.desktop = DesktopBridge(self.sysctrl, self.executor)
        self.login1 = Login1Bridge(self.sysctrl, self.executor)

        self._wifi_refresh_lock = threading.Lock()
        self._wifi_dirty = False
        self._bt_refresh_lock = threading.Lock()
        self._bt_dirty = False
        self._brightness_push_lock = threading.Lock()
        self._brightness_dirty = False
        self._volume_push_lock = threading.Lock()
        self._volume_dirty = False
        self._session_helper_stop = threading.Event()
        self._session_helper_lock = threading.Lock()
        self._session_helper_write_lock = threading.Lock()
        self._session_helper_proc: subprocess.Popen[str] | None = None

    def _on_rfkill_blocked(self, blocked: bool) -> None:
        self.bluez.request_power(not blocked, sync_rfkill=False)

    @staticmethod
    def _is_display_on() -> bool:
        for path in (
            "/sys/class/backlight/panel0-backlight/brightness",
            "/sys/class/leds/lcd-backlight/brightness",
        ):
            try:
                with open(path, encoding="utf-8") as f:
                    return int(f.read().strip()) > 0
            except (OSError, ValueError):
                continue
        return True

    def start(self) -> None:
        if self.rfkill is not None:
            try:
                self.rfkill.start()
            except Exception as exc:
                LOG.warning("Failed to start virtual FUSE rfkill at %s: %s", RFKILL_DEV_PATH, exc)
        else:
            # Detach any stale FUSE rfkill mount left behind by an older bridge.
            # Mounting FUSE on /dev/rfkill causes plasmashell FUSE_POLL spin and s2idle freezer deadlocks;
            # BlueDevil/Plasma BT power toggling works directly via org.bluez.Adapter1.Powered.
            try:
                VirtualRfkillFuse(lambda _b: None)._cleanup_stale_mounts()
            except Exception:
                pass
            LOG.info("Virtual FUSE rfkill disabled; using org.bluez D-Bus Adapter1.Powered directly")
        for svc in (self.nm, self.bluez, self.locale1, self.hostname1, self.timedate1, self.desktop, self.login1):
            svc.connect()
            svc.init_objects()

        self.sysctrl.start()
        self._session_helper_stop.clear()
        threading.Thread(
            target=self._session_helper_loop,
            name="session-inhibit-helper",
            daemon=True,
        ).start()
        # Low-frequency safety refresh (event-driven updates come from sysctrl; skip when screen off)
        GLib.timeout_add_seconds(120, self._safety_poll)

    def stop(self) -> None:
        self._session_helper_stop.set()
        with self._session_helper_lock:
            proc = self._session_helper_proc
        if proc is not None:
            try:
                if proc.stdin is not None:
                    proc.stdin.close()
            except Exception:
                pass
            try:
                if proc.poll() is None:
                    proc.terminate()
            except Exception:
                pass
        self.sysctrl.stop()
        if self.rfkill is not None:
            self.rfkill.stop()
        self.executor.shutdown(wait=False)

    def _send_session_user_activity(self) -> None:
        try:
            self.sysctrl.call("user_activity", {"onlyIfLinuxForeground": True}, timeout=2.0)
        except Exception as exc:
            LOG.debug("session user_activity call failed: %s", exc)

    def _send_to_session_helper(self, payload: dict[str, Any]) -> bool:
        with self._session_helper_lock:
            proc = self._session_helper_proc
        if proc is None or proc.stdin is None or proc.poll() is not None:
            return False
        line = json.dumps(payload, separators=(",", ":")) + "\n"
        with self._session_helper_write_lock:
            try:
                proc.stdin.write(line)
                proc.stdin.flush()
                return True
            except OSError:
                return False

    def _handle_session_helper_cmd(self, req: dict[str, Any]) -> None:
        req_id = req.get("req_id")
        cmd = str(req.get("cmd", ""))
        params = req.get("params") if isinstance(req.get("params"), dict) else {}
        rpc_map = {
            "brightness_get": "get_active_brightness",
            "brightness_set": "set_active_brightness",
            "brightness_step": "step_active_brightness",
            "volume_get": "get_volume",
            "volume_set": "set_volume",
            "volume_step": "step_volume",
            "volume_toggle_mute": "toggle_mute",
        }
        rpc_method = rpc_map.get(cmd)
        if not rpc_method:
            if req_id is not None:
                self._send_to_session_helper({"reply_id": req_id, "ok": False, "error": f"unknown cmd: {cmd}"})
            return
        try:
            res = self.sysctrl.call(rpc_method, params, timeout=5.0)
            if req_id is not None:
                self._send_to_session_helper({"reply_id": req_id, "ok": True, "result": res})
        except Exception as exc:
            LOG.debug("session helper cmd %s failed: %s", cmd, exc)
            if req_id is not None:
                self._send_to_session_helper({"reply_id": req_id, "ok": False, "error": str(exc)})

    def _session_helper_loop(self) -> None:
        session_env = {
            "PATH": "/usr/local/bin:/usr/bin:/bin",
            "HOME": "/home/droid",
            "USER": "droid",
            "LOGNAME": "droid",
            "LANG": "zh_CN.UTF-8",
            "PYTHONUTF8": "1",
            "XDG_RUNTIME_DIR": "/tmp/xdg-runtime-droid",
            "DBUS_SESSION_BUS_ADDRESS": "unix:path=/tmp/xdg-runtime-droid/bus",
        }
        script_path = os.path.abspath(__file__)
        while not self._session_helper_stop.is_set():
            proc: subprocess.Popen[str] | None = None
            try:
                proc = subprocess.Popen(
                    [sys.executable, script_path, "--session-helper"],
                    stdin=subprocess.PIPE,
                    stdout=subprocess.PIPE,
                    stderr=None,
                    text=True,
                    bufsize=1,
                    env=session_env,
                    user=1000,
                    group=100,
                    extra_groups=[],
                )
                with self._session_helper_lock:
                    self._session_helper_proc = proc
                self._schedule_brightness_push()
                self._schedule_volume_push()
                if proc.stdout is not None:
                    for raw_line in proc.stdout:
                        if self._session_helper_stop.is_set():
                            break
                        msg = raw_line.strip()
                        if not msg:
                            continue
                        if msg in ("KEEPALIVE", "ACTIVITY"):
                            self.executor.submit(self._send_session_user_activity)
                        elif msg.startswith("{"):
                            try:
                                parsed = json.loads(msg)
                            except json.JSONDecodeError:
                                continue
                            if isinstance(parsed, dict):
                                self.executor.submit(self._handle_session_helper_cmd, parsed)
            except Exception as exc:
                LOG.warning("Session inhibit helper loop error: %s", exc)
            finally:
                with self._session_helper_lock:
                    if self._session_helper_proc is proc:
                        self._session_helper_proc = None
                if proc is not None:
                    try:
                        if proc.stdin is not None:
                            proc.stdin.close()
                    except Exception:
                        pass
                    try:
                        if proc.poll() is None:
                            proc.terminate()
                            proc.wait(timeout=1.0)
                    except Exception:
                        try:
                            proc.kill()
                        except Exception:
                            pass
            if not self._session_helper_stop.is_set():
                self._session_helper_stop.wait(2.0)

    def _on_sysctrl_connect(self) -> None:
        self._schedule_wifi_refresh()
        self._schedule_bt_refresh()
        self._schedule_brightness_push()
        self._schedule_volume_push()

    def _on_sysctrl_event(self, event: str) -> None:
        if event == "wifi_changed":
            self._schedule_wifi_refresh()
        elif event == "bt_changed":
            self._schedule_bt_refresh()
        elif event in ("brightness_changed", "display_changed"):
            self._schedule_brightness_push()
        elif event == "volume_changed":
            self._schedule_volume_push()

    def _schedule_brightness_push(self) -> None:
        with self._brightness_push_lock:
            if self._brightness_dirty:
                return
            self._brightness_dirty = True

        def job() -> None:
            try:
                while True:
                    with self._brightness_push_lock:
                        self._brightness_dirty = False
                    try:
                        st = self.sysctrl.call("get_active_brightness", {}, timeout=5.0)
                        self._send_to_session_helper({"push": "brightness_state", "data": st})
                    except Exception as exc:
                        LOG.debug("brightness push failed: %s", exc)
                    with self._brightness_push_lock:
                        if not self._brightness_dirty:
                            break
            finally:
                with self._brightness_push_lock:
                    self._brightness_dirty = False

        self.executor.submit(job)

    def _schedule_volume_push(self) -> None:
        with self._volume_push_lock:
            if self._volume_dirty:
                return
            self._volume_dirty = True

        def job() -> None:
            try:
                while True:
                    with self._volume_push_lock:
                        self._volume_dirty = False
                    try:
                        st = self.sysctrl.call("get_volume", {}, timeout=5.0)
                        self._send_to_session_helper({"push": "volume_state", "data": st})
                    except Exception as exc:
                        LOG.debug("volume push failed: %s", exc)
                    with self._volume_push_lock:
                        if not self._volume_dirty:
                            break
            finally:
                with self._volume_push_lock:
                    self._volume_dirty = False

        self.executor.submit(job)

    def _safety_poll(self) -> bool:
        if not self._is_display_on():
            return True
        self._schedule_wifi_refresh()
        self._schedule_bt_refresh()
        return True

    def _schedule_wifi_refresh(self) -> None:
        with self._wifi_refresh_lock:
            if self._wifi_dirty:
                return
            self._wifi_dirty = True

        def job() -> None:
            try:
                while True:
                    with self._wifi_refresh_lock:
                        self._wifi_dirty = False
                    try:
                        st = self.sysctrl.call("wifi_status", {}, timeout=10.0)
                        GLib.idle_add(self.nm.apply_status, st)
                    except Exception as exc:
                        LOG.debug("wifi_status refresh failed: %s", exc)
                    with self._wifi_refresh_lock:
                        if not self._wifi_dirty:
                            break
            finally:
                with self._wifi_refresh_lock:
                    self._wifi_dirty = False

        self.executor.submit(job)

    def _schedule_bt_refresh(self) -> None:
        with self._bt_refresh_lock:
            if self._bt_dirty:
                return
            self._bt_dirty = True

        def job() -> None:
            try:
                while True:
                    with self._bt_refresh_lock:
                        self._bt_dirty = False
                    try:
                        st = self.sysctrl.call("bt_status", {}, timeout=10.0)
                        GLib.idle_add(self.bluez.apply_status, st)
                    except Exception as exc:
                        LOG.debug("bt_status refresh failed: %s", exc)
                    with self._bt_refresh_lock:
                        if not self._bt_dirty:
                            break
            finally:
                with self._bt_refresh_lock:
                    self._bt_dirty = False

        self.executor.submit(job)


SCREENSAVER_XML = """
<node>
  <interface name="org.freedesktop.ScreenSaver">
    <method name="Inhibit">
      <arg type="s" name="application_name" direction="in"/>
      <arg type="s" name="reason_for_inhibit" direction="in"/>
      <arg type="u" name="cookie" direction="out"/>
    </method>
    <method name="UnInhibit">
      <arg type="u" name="cookie" direction="in"/>
    </method>
    <method name="GetActive">
      <arg type="b" name="active" direction="out"/>
    </method>
    <method name="GetSessionIdleTime">
      <arg type="u" name="seconds" direction="out"/>
    </method>
    <method name="SimulateUserActivity"/>
  </interface>
</node>
"""

SCREEN_BRIGHTNESS_XML = """
<node>
  <interface name="org.kde.ScreenBrightness">
    <property access="read" type="as" name="DisplaysDBusNames"/>
    <signal name="DisplayAdded">
      <arg type="s" name="display_dbus_name"/>
    </signal>
    <signal name="DisplayRemoved">
      <arg type="s" name="display_dbus_name"/>
    </signal>
    <method name="AdjustBrightnessRatio">
      <arg direction="in" type="d" name="delta"/>
      <arg direction="in" type="u" name="flags"/>
    </method>
    <method name="AdjustBrightnessRatioWithContext">
      <arg direction="in" type="d" name="delta"/>
      <arg direction="in" type="u" name="flags"/>
      <arg direction="in" type="s" name="source_client_context"/>
    </method>
    <method name="AdjustBrightnessStep">
      <arg direction="in" type="u" name="step_action"/>
      <arg direction="in" type="u" name="flags"/>
    </method>
    <method name="AdjustBrightnessStepWithContext">
      <arg direction="in" type="u" name="step_action"/>
      <arg direction="in" type="u" name="flags"/>
      <arg direction="in" type="s" name="source_client_context"/>
    </method>
    <signal name="BrightnessChanged">
      <arg type="s" name="display_dbus_name"/>
      <arg type="i" name="brightness"/>
      <arg type="s" name="source_client_name"/>
      <arg type="s" name="source_client_context"/>
    </signal>
    <signal name="BrightnessRangeChanged">
      <arg type="s" name="display_dbus_name"/>
      <arg type="i" name="max_brightness"/>
      <arg type="i" name="brightness"/>
    </signal>
  </interface>
  <interface name="org.kde.ScreenBrightness.Display">
    <property access="read" type="s" name="Label"/>
    <property access="read" type="b" name="IsInternal"/>
    <property access="read" type="i" name="MaxBrightness"/>
    <property access="read" type="i" name="Brightness"/>
    <method name="SetBrightness">
      <arg direction="in" type="i" name="brightness"/>
      <arg direction="in" type="u" name="flags"/>
    </method>
    <method name="SetBrightnessWithContext">
      <arg direction="in" type="i" name="brightness"/>
      <arg direction="in" type="u" name="flags"/>
      <arg direction="in" type="s" name="source_client_context"/>
    </method>
  </interface>
  <interface name="org.kde.Solid.PowerManagement.Actions.BrightnessControl">
    <method name="brightness">
      <arg direction="out" type="i" name="brightness"/>
    </method>
    <method name="brightnessMax">
      <arg direction="out" type="i" name="max"/>
    </method>
    <method name="setBrightness">
      <arg direction="in" type="i" name="brightness"/>
    </method>
    <method name="setBrightnessSilent">
      <arg direction="in" type="i" name="brightness"/>
    </method>
    <signal name="brightnessChanged">
      <arg type="i" name="brightness"/>
    </signal>
    <signal name="brightnessMaxChanged">
      <arg type="i" name="max"/>
    </signal>
  </interface>
</node>
"""

_C_ENV_EXTRA = {"LC_ALL": "C", "LANG": "C"}
_AAUDIO_SINK_NAME = "sheng_android_aaudio"
_BRIGHTNESS_SHORTCUTS = (
    ("org_kde_powerdevil", "Increase Screen Brightness", "Power Management", "Increase Screen Brightness", 16777394),
    ("org_kde_powerdevil", "Decrease Screen Brightness", "Power Management", "Decrease Screen Brightness", 16777395),
    ("org_kde_powerdevil", "Increase Screen Brightness Small", "Power Management", "Increase Screen Brightness by 1%", 50331826),
    ("org_kde_powerdevil", "Decrease Screen Brightness Small", "Power Management", "Decrease Screen Brightness by 1%", 50331827),
)
_KMIX_VOLUME_SHORTCUTS = (
    ("kmix", "increase_volume", "Audio Volume", "Increase Volume", 16777330),
    ("kmix", "decrease_volume", "Audio Volume", "Decrease Volume", 16777328),
    ("kmix", "mute", "Audio Volume", "Mute", 16777329),
    ("kmix", "increase_volume_small", "Audio Volume", "Increase Volume by 1%", 50331762),
    ("kmix", "decrease_volume_small", "Audio Volume", "Decrease Volume by 1%", 50331760),
)


class _ParentPipeClient:
    """Thread-safe newline JSON RPC + push receiver over stdin/stdout to BridgeRunner."""

    def __init__(self, on_push: Callable[[str, dict[str, Any]], None], on_eof: Callable[[], None]) -> None:
        self._on_push = on_push
        self._on_eof = on_eof
        self._write_lock = threading.Lock()
        self._pending_lock = threading.Lock()
        self._next_id = 1
        self._pending: dict[int, tuple[threading.Event, dict[str, Any]]] = {}
        self._closed = False
        self._reader_thread = threading.Thread(target=self._read_loop, name="helper-stdin-watch", daemon=True)

    def start(self) -> None:
        self._reader_thread.start()

    def send_raw_line(self, line: str) -> bool:
        with self._write_lock:
            if self._closed:
                return False
            try:
                sys.stdout.write(line + "\n")
                sys.stdout.flush()
                return True
            except (BrokenPipeError, OSError):
                self._closed = True
                return False

    def call(self, cmd: str, params: dict[str, Any] | None = None, timeout: float = 5.0) -> dict[str, Any]:
        ev = threading.Event()
        box: dict[str, Any] = {}
        with self._pending_lock:
            if self._closed:
                raise RuntimeError("parent pipe closed")
            req_id = self._next_id
            self._next_id += 1
            self._pending[req_id] = (ev, box)

        payload = json.dumps(
            {"req_id": req_id, "cmd": cmd, "params": params or {}},
            separators=(",", ":"),
        )
        if not self.send_raw_line(payload):
            with self._pending_lock:
                self._pending.pop(req_id, None)
            raise RuntimeError("parent pipe write failed")

        if not ev.wait(timeout):
            with self._pending_lock:
                self._pending.pop(req_id, None)
            raise TimeoutError(f"parent RPC '{cmd}' timed out")

        if not box.get("ok", False):
            raise RuntimeError(str(box.get("error") or f"parent RPC '{cmd}' failed"))
        res = box.get("result")
        return res if isinstance(res, dict) else {"value": res}

    def _read_loop(self) -> None:
        try:
            for raw_line in sys.stdin:
                line = raw_line.strip()
                if not line or not line.startswith("{"):
                    continue
                try:
                    msg = json.loads(line)
                except json.JSONDecodeError:
                    continue
                if not isinstance(msg, dict):
                    continue
                if "reply_id" in msg:
                    rid = msg.get("reply_id")
                    with self._pending_lock:
                        entry = self._pending.pop(rid, None)
                    if entry is not None:
                        ev, box = entry
                        box.update(msg)
                        ev.set()
                elif "push" in msg:
                    push_name = str(msg.get("push", ""))
                    data = msg.get("data") if isinstance(msg.get("data"), dict) else {}
                    try:
                        self._on_push(push_name, data)
                    except Exception:
                        pass
        except OSError:
            pass
        finally:
            with self._pending_lock:
                self._closed = True
                for _rid, (ev, box) in list(self._pending.items()):
                    box["ok"] = False
                    box["error"] = "parent pipe EOF"
                    ev.set()
                self._pending.clear()
            self._on_eof()


class _KdeBrightnessBridge:
    """
    Exposes Plasma 6.3 org.kde.ScreenBrightness (+ legacy BrightnessControl) on
    the session bus and binds KGlobalAccel brightness keys -> Android Display 0
    backlight or external monitor brightness engine + native KDE Brightness OSD.
    """

    ROOT_PATH = "/org/kde/ScreenBrightness"
    ROOT_IFACE = "org.kde.ScreenBrightness"
    DISP_IFACE = "org.kde.ScreenBrightness.Display"
    LEGACY_PATH = "/org/kde/Solid/PowerManagement/Actions/BrightnessControl"
    LEGACY_IFACE = "org.kde.Solid.PowerManagement.Actions.BrightnessControl"

    def __init__(
        self,
        conn: Gio.DBusConnection,
        pipe: _ParentPipeClient,
        executor: ThreadPoolExecutor,
    ) -> None:
        self.conn = conn
        self.pipe = pipe
        self.executor = executor
        self._node_info = Gio.DBusNodeInfo.new_for_xml(SCREEN_BRIGHTNESS_XML)
        self._root_iface_info = self._node_info.lookup_interface(self.ROOT_IFACE)
        self._disp_iface_info = self._node_info.lookup_interface(self.DISP_IFACE)
        self._legacy_iface_info = self._node_info.lookup_interface(self.LEGACY_IFACE)

        self._root_reg_id = 0
        self._disp_reg_id = 0
        self._legacy_reg_id = 0
        self._kga_sub_id = 0

        self._display_key = "display_0"
        self._display_id = 0
        self._label = "内置屏幕"
        self._is_internal = True
        self._brightness = 50
        self._min_brightness = 1
        self._max_brightness = 100

        self._set_lock = threading.Lock()
        self._pending_set: tuple[int, bool, str, str] | None = None
        self._set_worker_running = False

    def start(self) -> None:
        self._root_reg_id = self.conn.register_object(
            self.ROOT_PATH,
            self._root_iface_info,
            self._on_root_method,
            self._on_root_get_prop,
            None,
        )
        self._legacy_reg_id = self.conn.register_object(
            self.LEGACY_PATH,
            self._legacy_iface_info,
            self._on_legacy_method,
            None,
            None,
        )
        self._register_display_object(self._display_key)

        for bus_name in ("org.kde.ScreenBrightness", "org.kde.Solid.PowerManagement"):
            try:
                self.conn.call_sync(
                    "org.freedesktop.DBus",
                    "/org/freedesktop/DBus",
                    "org.freedesktop.DBus",
                    "RequestName",
                    GLib.Variant("(su)", (bus_name, 0x1 | 0x2 | 0x4)),
                    GLib.VariantType("(u)"),
                    Gio.DBusCallFlags.NONE,
                    2000,
                    None,
                )
            except Exception:
                pass

        self._kga_sub_id = self.conn.signal_subscribe(
            "org.kde.kglobalaccel",
            "org.kde.kglobalaccel.Component",
            "globalShortcutPressed",
            "/component/org_kde_powerdevil",
            None,
            Gio.DBusSignalFlags.NONE,
            self._on_global_shortcut_pressed,
        )
        self.executor.submit(self._initial_sync)
        self.executor.submit(self.setup_kglobalaccel_shortcuts)

    def stop(self) -> None:
        if self._kga_sub_id:
            self.conn.signal_unsubscribe(self._kga_sub_id)
            self._kga_sub_id = 0
        for attr in ("_disp_reg_id", "_root_reg_id", "_legacy_reg_id"):
            rid = getattr(self, attr, 0)
            setattr(self, attr, 0)
            if rid:
                try:
                    self.conn.unregister_object(rid)
                except Exception:
                    pass

    def _register_display_object(self, key: str) -> None:
        if self._disp_reg_id:
            try:
                self.conn.unregister_object(self._disp_reg_id)
            except Exception:
                pass
            self._disp_reg_id = 0
        self._disp_reg_id = self.conn.register_object(
            f"{self.ROOT_PATH}/{key}",
            self._disp_iface_info,
            self._on_disp_method,
            self._on_disp_get_prop,
            None,
        )

    def _initial_sync(self) -> None:
        try:
            st = self.pipe.call("brightness_get", {}, timeout=4.0)
            GLib.idle_add(self.apply_state, st, "", "")
        except Exception:
            pass

    def setup_kglobalaccel_shortcuts(self) -> None:
        if self.conn.is_closed():
            return
        # Use pure int-array (ai) KGlobalAccel v1 methods (setShortcut / shortcut / setForeignShortcut)
        # to avoid Qt6 QKeySequence struct marshalling mismatches in libdbus inside kwin_wayland.
        for comp, action, friendly_comp, friendly_action, qt_key in _BRIGHTNESS_SHORTCUTS:
            action_id = [comp, action, friendly_comp, friendly_action]
            try:
                self.conn.call_sync(
                    "org.kde.kglobalaccel",
                    "/kglobalaccel",
                    "org.kde.KGlobalAccel",
                    "doRegister",
                    GLib.Variant("(as)", (action_id,)),
                    None,
                    Gio.DBusCallFlags.NONE,
                    2000,
                    None,
                )
                res = self.conn.call_sync(
                    "org.kde.kglobalaccel",
                    "/kglobalaccel",
                    "org.kde.KGlobalAccel",
                    "setShortcut",
                    GLib.Variant("(asaiu)", (action_id, [qt_key], 2)),
                    GLib.VariantType("(ai)"),
                    Gio.DBusCallFlags.NONE,
                    2000,
                    None,
                )
                bound = res.unpack()[0] if res is not None else []
                if not bound:
                    self.conn.call_sync(
                        "org.kde.kglobalaccel",
                        "/kglobalaccel",
                        "org.kde.KGlobalAccel",
                        "setShortcut",
                        GLib.Variant("(asaiu)", (action_id, [qt_key], 2 | 4)),
                        GLib.VariantType("(ai)"),
                        Gio.DBusCallFlags.NONE,
                        2000,
                        None,
                    )
            except Exception:
                pass

        # Ensure kmix (plasma-pa / audioshortcutsservice) volume keys are bound to defaults if empty
        for comp, action, friendly_comp, friendly_action, qt_key in _KMIX_VOLUME_SHORTCUTS:
            action_id = [comp, action, friendly_comp, friendly_action]
            try:
                cur_res = self.conn.call_sync(
                    "org.kde.kglobalaccel",
                    "/kglobalaccel",
                    "org.kde.KGlobalAccel",
                    "shortcut",
                    GLib.Variant("(as)", (action_id,)),
                    GLib.VariantType("(ai)"),
                    Gio.DBusCallFlags.NONE,
                    2000,
                    None,
                )
                cur_keys = cur_res.unpack()[0] if cur_res is not None else []
                if not cur_keys:
                    self.conn.call_sync(
                        "org.kde.kglobalaccel",
                        "/kglobalaccel",
                        "org.kde.KGlobalAccel",
                        "setForeignShortcut",
                        GLib.Variant("(asai)", (action_id, [qt_key])),
                        None,
                        Gio.DBusCallFlags.NONE,
                        2000,
                        None,
                    )
            except Exception:
                pass

    def _emit_signal(self, path: str, iface: str, name: str, variant: GLib.Variant) -> None:
        if self.conn.is_closed():
            return
        try:
            self.conn.emit_signal(None, path, iface, name, variant)
        except Exception:
            pass

    def _show_osd(self, percent: int) -> None:
        if self.conn.is_closed():
            return
        pct = max(0, min(100, int(percent)))
        try:
            self.conn.call(
                "org.kde.plasmashell",
                "/org/kde/osdService",
                "org.kde.osdService",
                "brightnessChanged",
                GLib.Variant("(i)", (pct,)),
                None,
                Gio.DBusCallFlags.NONE,
                1000,
                None,
                None,
                None,
            )
        except Exception:
            pass

    def apply_state(self, data: dict[str, Any], source_client: str = "", source_ctx: str = "") -> bool:
        if not isinstance(data, dict) or not data.get("ok", True):
            return False
        new_disp_id = int(data.get("displayId", self._display_id))
        new_key = str(data.get("displayKey") or f"display_{new_disp_id}")
        new_label = str(data.get("label") or ("内置屏幕" if new_disp_id <= 0 else "外接显示器"))
        new_internal = bool(data.get("isInternal", new_disp_id <= 0))
        new_min = int(data.get("minBrightness", 1 if new_internal else 10))
        new_max = int(data.get("maxBrightness", 100))
        new_val = max(0, min(new_max, int(data.get("brightness", self._brightness))))

        old_key = self._display_key
        old_val = self._brightness
        old_max = self._max_brightness
        display_switched = (
            new_key != old_key or new_label != self._label or new_internal != self._is_internal
        )

        self._display_id = new_disp_id
        self._display_key = new_key
        self._label = new_label
        self._is_internal = new_internal
        self._min_brightness = new_min
        self._max_brightness = new_max
        self._brightness = new_val

        if display_switched:
            self._register_display_object(new_key)
            if old_key != new_key:
                self._emit_signal(self.ROOT_PATH, self.ROOT_IFACE, "DisplayRemoved", GLib.Variant("(s)", (old_key,)))
                self._emit_signal(self.ROOT_PATH, self.ROOT_IFACE, "DisplayAdded", GLib.Variant("(s)", (new_key,)))
                self._emit_signal(
                    self.ROOT_PATH,
                    "org.freedesktop.DBus.Properties",
                    "PropertiesChanged",
                    GLib.Variant(
                        "(sa{sv}as)",
                        (self.ROOT_IFACE, {"DisplaysDBusNames": GLib.Variant("as", [new_key])}, []),
                    ),
                )
            else:
                self._emit_signal(
                    f"{self.ROOT_PATH}/{new_key}",
                    "org.freedesktop.DBus.Properties",
                    "PropertiesChanged",
                    GLib.Variant(
                        "(sa{sv}as)",
                        (
                            self.DISP_IFACE,
                            {
                                "Label": GLib.Variant("s", new_label),
                                "IsInternal": GLib.Variant("b", new_internal),
                                "Brightness": GLib.Variant("i", new_val),
                                "MaxBrightness": GLib.Variant("i", new_max),
                            },
                            [],
                        ),
                    ),
                )

        if old_max != new_max:
            self._emit_signal(
                self.ROOT_PATH,
                self.ROOT_IFACE,
                "BrightnessRangeChanged",
                GLib.Variant("(sii)", (new_key, new_max, new_val)),
            )
            self._emit_signal(
                self.LEGACY_PATH,
                self.LEGACY_IFACE,
                "brightnessMaxChanged",
                GLib.Variant("(i)", (new_max,)),
            )

        if display_switched or old_val != new_val:
            self._emit_signal(
                self.ROOT_PATH,
                self.ROOT_IFACE,
                "BrightnessChanged",
                GLib.Variant("(siss)", (new_key, new_val, source_client, source_ctx)),
            )
            self._emit_signal(
                f"{self.ROOT_PATH}/{new_key}",
                "org.freedesktop.DBus.Properties",
                "PropertiesChanged",
                GLib.Variant(
                    "(sa{sv}as)",
                    (self.DISP_IFACE, {"Brightness": GLib.Variant("i", new_val)}, []),
                ),
            )
            self._emit_signal(
                self.LEGACY_PATH,
                self.LEGACY_IFACE,
                "brightnessChanged",
                GLib.Variant("(i)", (new_val,)),
            )
        return False

    def _enqueue_set_brightness(self, value: int, show_osd: bool, sender: str, ctx: str) -> None:
        with self._set_lock:
            self._pending_set = (int(value), bool(show_osd), sender, ctx)
            if self._set_worker_running:
                return
            self._set_worker_running = True

        def worker() -> None:
            try:
                while True:
                    with self._set_lock:
                        item = self._pending_set
                        self._pending_set = None
                        if item is None:
                            self._set_worker_running = False
                            return
                    target_val, want_osd, src_sender, src_ctx = item
                    try:
                        res = self.pipe.call("brightness_set", {"brightness": target_val}, timeout=4.0)
                        GLib.idle_add(self._finish_brightness_op, res, want_osd, src_sender, src_ctx)
                    except Exception:
                        pass
            finally:
                with self._set_lock:
                    self._set_worker_running = False

        self.executor.submit(worker)

    def _step_brightness_async(self, delta: int, show_osd: bool, sender: str = "", ctx: str = "") -> None:
        def worker() -> None:
            try:
                res = self.pipe.call("brightness_step", {"delta": int(delta)}, timeout=4.0)
                GLib.idle_add(self._finish_brightness_op, res, show_osd, sender, ctx)
            except Exception:
                pass

        self.executor.submit(worker)

    def _finish_brightness_op(self, res: dict[str, Any], show_osd: bool, sender: str, ctx: str) -> bool:
        self.apply_state(res, sender, ctx)
        if show_osd:
            self._show_osd(self._brightness)
        return False

    def _on_global_shortcut_pressed(
        self,
        _conn: Gio.DBusConnection,
        _sender: str,
        _path: str,
        _iface: str,
        _sig: str,
        params: GLib.Variant,
    ) -> None:
        comp, action, _ts = params.unpack()
        if comp != "org_kde_powerdevil":
            return
        step_map = {
            "Increase Screen Brightness": 5,
            "Decrease Screen Brightness": -5,
            "Increase Screen Brightness Small": 1,
            "Decrease Screen Brightness Small": -1,
        }
        delta = step_map.get(action)
        if delta is not None:
            self._step_brightness_async(delta, show_osd=True)

    def _on_root_get_prop(
        self,
        _conn: Gio.DBusConnection,
        _sender: str,
        _path: str,
        _iface: str,
        prop: str,
    ) -> GLib.Variant | None:
        if prop == "DisplaysDBusNames":
            return GLib.Variant("as", [self._display_key])
        return None

    def _on_root_method(
        self,
        _conn: Gio.DBusConnection,
        sender: str,
        _path: str,
        _iface: str,
        method: str,
        params: GLib.Variant,
        inv: Gio.DBusMethodInvocation,
    ) -> None:
        if method in ("AdjustBrightnessStep", "AdjustBrightnessStepWithContext"):
            unpacked = params.unpack()
            step_action = int(unpacked[0])
            flags = int(unpacked[1])
            ctx = str(unpacked[2]) if len(unpacked) >= 3 else ""
            delta = {0: 5, 1: -5, 2: 1, 3: -1}.get(step_action, 0)
            inv.return_value(None)
            if delta != 0:
                self._step_brightness_async(delta, show_osd=((flags & 1) == 0), sender=sender, ctx=ctx)
        elif method in ("AdjustBrightnessRatio", "AdjustBrightnessRatioWithContext"):
            unpacked = params.unpack()
            ratio_delta = float(unpacked[0])
            flags = int(unpacked[1])
            ctx = str(unpacked[2]) if len(unpacked) >= 3 else ""
            delta = int(round(ratio_delta * self._max_brightness))
            if delta == 0 and ratio_delta != 0.0:
                delta = 1 if ratio_delta > 0 else -1
            inv.return_value(None)
            if delta != 0:
                self._step_brightness_async(delta, show_osd=((flags & 1) == 0), sender=sender, ctx=ctx)
        else:
            inv.return_error_literal(Gio.dbus_error_quark(), Gio.DBusError.UNKNOWN_METHOD, method)

    def _on_disp_get_prop(
        self,
        _conn: Gio.DBusConnection,
        _sender: str,
        _path: str,
        _iface: str,
        prop: str,
    ) -> GLib.Variant | None:
        if prop == "Label":
            return GLib.Variant("s", self._label)
        if prop == "IsInternal":
            return GLib.Variant("b", self._is_internal)
        if prop == "MaxBrightness":
            return GLib.Variant("i", self._max_brightness)
        if prop == "Brightness":
            return GLib.Variant("i", self._brightness)
        return None

    def _on_disp_method(
        self,
        _conn: Gio.DBusConnection,
        sender: str,
        _path: str,
        _iface: str,
        method: str,
        params: GLib.Variant,
        inv: Gio.DBusMethodInvocation,
    ) -> None:
        if method in ("SetBrightness", "SetBrightnessWithContext"):
            unpacked = params.unpack()
            target = int(unpacked[0])
            flags = int(unpacked[1])
            ctx = str(unpacked[2]) if len(unpacked) >= 3 else ""
            inv.return_value(None)
            self._enqueue_set_brightness(target, show_osd=((flags & 1) == 0), sender=sender, ctx=ctx)
        else:
            inv.return_error_literal(Gio.dbus_error_quark(), Gio.DBusError.UNKNOWN_METHOD, method)

    def _on_legacy_method(
        self,
        _conn: Gio.DBusConnection,
        sender: str,
        _path: str,
        _iface: str,
        method: str,
        params: GLib.Variant,
        inv: Gio.DBusMethodInvocation,
    ) -> None:
        if method == "brightness":
            inv.return_value(GLib.Variant("(i)", (self._brightness,)))
        elif method == "brightnessMax":
            inv.return_value(GLib.Variant("(i)", (self._max_brightness,)))
        elif method == "setBrightness":
            (val,) = params.unpack()
            inv.return_value(None)
            self._enqueue_set_brightness(int(val), show_osd=True, sender=sender, ctx="")
        elif method == "setBrightnessSilent":
            (val,) = params.unpack()
            inv.return_value(None)
            self._enqueue_set_brightness(int(val), show_osd=False, sender=sender, ctx="")
        else:
            inv.return_error_literal(Gio.dbus_error_quark(), Gio.DBusError.UNKNOWN_METHOD, method)


class _PipeWireVolumeBridge:
    """
    Event-driven (pactl subscribe, 0.0% idle CPU) bidirectional volume/mute sync
    between PipeWire sink sheng_android_aaudio and Android AudioManager STREAM_MUSIC.

    Clamps PipeWire channelmix.min-volume / channelmix.max-volume to 1.0 when unmuted
    (0.0 when muted or 0%) so plasma-pa tray slider & KDE Volume OSD display the exact
    percentage while Android STREAM_MUSIC remains the single gain stage (ZERO double attenuation).
    """

    def __init__(
        self,
        pipe: _ParentPipeClient,
        executor: ThreadPoolExecutor,
        stop_event: threading.Event,
    ) -> None:
        self.pipe = pipe
        self.executor = executor
        self._stop = stop_event
        self._env = dict(os.environ)
        self._env.update(_C_ENV_EXTRA)
        self._lock = threading.Lock()
        self._sub_proc: subprocess.Popen[str] | None = None
        self._sink_id: int | None = None
        self._last_clamp: tuple[int, float] | None = None
        self._last_linux_state: tuple[int, bool] | None = None
        self._last_linux_send_ts = 0.0
        self._last_linux_send_state: tuple[int, bool] = (-1, False)
        self._android_sync_active = False
        self._android_sync_done_ts = 0.0
        self._recent_android_targets: deque[tuple[float, int, bool]] = deque(maxlen=32)
        self._pending_android_apply: tuple[int, bool] | None = None
        self._android_apply_running = False
        self._pending_android_push: tuple[int, bool] | None = None
        self._push_worker_running = False
        self._thread = threading.Thread(target=self._subscribe_loop, name="pw-volume-sync", daemon=True)

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        with self._lock:
            proc = self._sub_proc
        if proc is not None:
            try:
                proc.terminate()
            except Exception:
                pass

    def _run_cmd(self, argv: list[str], timeout: float = 2.0) -> str | None:
        try:
            res = subprocess.run(
                argv,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                env=self._env,
                timeout=timeout,
                check=False,
            )
            if res.returncode == 0:
                return res.stdout
        except Exception:
            pass
        return None

    def _resolve_sink_id(self) -> int | None:
        out = self._run_cmd(["pactl", "list", "sinks", "short"], timeout=2.0)
        if not out:
            return None
        for line in out.splitlines():
            parts = line.split("\t")
            if len(parts) >= 2 and parts[1].strip() == _AAUDIO_SINK_NAME:
                try:
                    return int(parts[0].strip())
                except ValueError:
                    pass
        return None

    def _read_sink_state(self) -> tuple[int | None, int, bool] | None:
        vol_out = self._run_cmd(["pactl", "get-sink-volume", _AAUDIO_SINK_NAME], timeout=2.0)
        mute_out = self._run_cmd(["pactl", "get-sink-mute", _AAUDIO_SINK_NAME], timeout=2.0)
        if not vol_out or not mute_out:
            return None
        pcts = [int(m) for m in re.findall(r"(\d+)%", vol_out)]
        if not pcts:
            return None
        pct = max(0, min(100, int(round(sum(pcts) / len(pcts)))))
        muted = "yes" in mute_out.lower()
        with self._lock:
            sid = self._sink_id
        if sid is None:
            sid = self._resolve_sink_id()
            with self._lock:
                self._sink_id = sid
        return (sid, pct, muted)

    def _apply_unity_clamp(self, node_id: int | None, pct: int, muted: bool) -> None:
        if node_id is None or node_id <= 0:
            return
        target = 0.0 if (muted or pct <= 0) else 1.0
        with self._lock:
            if self._last_clamp == (node_id, target):
                return
        param_str = f'{{ params = [ "channelmix.min-volume" {target:.1f} "channelmix.max-volume" {target:.1f} ] }}'
        out = self._run_cmd(["pw-cli", "s", str(node_id), "Props", param_str], timeout=2.0)
        if out is not None:
            with self._lock:
                self._last_clamp = (node_id, target)

    def apply_android_state(self, data: dict[str, Any]) -> None:
        if not isinstance(data, dict) or not data.get("ok", True):
            return
        pct = max(0, min(100, int(data.get("percent", 50))))
        muted = bool(data.get("muted", False))
        with self._lock:
            self._pending_android_apply = (pct, muted)
            if self._android_apply_running:
                return
            self._android_apply_running = True
        self.executor.submit(self._drain_android_apply_queue)

    def _drain_android_apply_queue(self) -> None:
        try:
            while not self._stop.is_set():
                with self._lock:
                    item = self._pending_android_apply
                    self._pending_android_apply = None
                    if item is None:
                        self._android_apply_running = False
                        return
                self._apply_android_state_once(item[0], item[1])
        finally:
            with self._lock:
                self._android_apply_running = False
                self._android_sync_active = False

    def _record_android_target_locked(self, now: float, pct: int, muted: bool) -> None:
        while self._recent_android_targets and (now - self._recent_android_targets[0][0]) > 1.5:
            self._recent_android_targets.popleft()
        self._recent_android_targets.append((now, pct, muted))

    def _matches_recent_android_target_locked(self, now: float, pct: int, muted: bool) -> bool:
        while self._recent_android_targets and (now - self._recent_android_targets[0][0]) > 1.5:
            self._recent_android_targets.popleft()
        if not self._recent_android_targets:
            return False
        for _ts, t_pct, t_muted in self._recent_android_targets:
            if abs(pct - t_pct) <= 1 and muted == t_muted:
                return True
        # Also suppress transient half-applied states (volume changed before mute or vice-versa)
        if (now - self._android_sync_done_ts) < 0.35:
            recent_pcts = {t_pct for _ts, t_pct, _m in self._recent_android_targets}
            recent_mutes = {t_m for _ts, _p, t_m in self._recent_android_targets}
            if any(abs(pct - rp) <= 1 for rp in recent_pcts) and muted in recent_mutes:
                return True
        return False

    def _apply_android_state_once(self, pct: int, muted: bool) -> None:
        now = time.monotonic()
        with self._lock:
            if (
                (now - self._last_linux_send_ts) < 0.7
                and abs(pct - self._last_linux_send_state[0]) <= 1
                and muted == self._last_linux_send_state[1]
            ):
                return
            sid = self._sink_id
        if sid is None:
            sid = self._resolve_sink_id()
            with self._lock:
                self._sink_id = sid
        if sid is None:
            return

        with self._lock:
            self._android_sync_active = True
            prev = self._last_linux_state
            self._record_android_target_locked(time.monotonic(), pct, muted)
            if prev is not None:
                # Record intermediate states so any in-flight pactl event is cleanly suppressed
                self._record_android_target_locked(time.monotonic(), pct, prev[1])
                self._record_android_target_locked(time.monotonic(), prev[0], muted)
            self._last_linux_state = (pct, muted)
        try:
            if muted:
                # Mute first, then sync volume percentage so there is never an unmuted glitch
                self._run_cmd(["pactl", "set-sink-mute", _AAUDIO_SINK_NAME, "1"], timeout=2.0)
                if pct > 0:
                    self._run_cmd(["pactl", "set-sink-volume", _AAUDIO_SINK_NAME, f"{pct}%"], timeout=2.0)
            else:
                # Set target volume first, then unmute so PipeWire never observes 0% unmuted!
                self._run_cmd(["pactl", "set-sink-volume", _AAUDIO_SINK_NAME, f"{pct}%"], timeout=2.0)
                self._run_cmd(["pactl", "set-sink-mute", _AAUDIO_SINK_NAME, "0"], timeout=2.0)
            self._apply_unity_clamp(sid, pct, muted)
        finally:
            done_now = time.monotonic()
            with self._lock:
                self._record_android_target_locked(done_now, pct, muted)
                self._android_sync_done_ts = done_now
                self._android_sync_active = False

    def _enqueue_linux_to_android(self, pct: int, muted: bool) -> None:
        with self._lock:
            self._pending_android_push = (pct, muted)
            if self._push_worker_running:
                return
            self._push_worker_running = True

        def worker() -> None:
            try:
                while not self._stop.is_set():
                    with self._lock:
                        item = self._pending_android_push
                        self._pending_android_push = None
                        if item is None:
                            self._push_worker_running = False
                            return
                        self._last_linux_send_ts = time.monotonic()
                        self._last_linux_send_state = item
                    target_pct, target_muted = item
                    try:
                        self.pipe.call(
                            "volume_set",
                            {"percent": target_pct, "muted": target_muted},
                            timeout=4.0,
                        )
                    except Exception:
                        pass
            finally:
                with self._lock:
                    self._push_worker_running = False

        self.executor.submit(worker)

    def _sync_initial_from_android(self) -> None:
        sid = self._resolve_sink_id()
        with self._lock:
            self._sink_id = sid
            self._last_clamp = None
        if sid is None:
            return
        try:
            st = self.pipe.call("volume_get", {}, timeout=4.0)
            if st.get("ok", True):
                pct = max(0, min(100, int(st.get("percent", 50))))
                muted = bool(st.get("muted", False))
                self._apply_android_state_once(pct, muted)
                return
        except Exception:
            pass
        cur = self._read_sink_state()
        if cur is not None:
            self._apply_unity_clamp(cur[0], cur[1], cur[2])

    def _handle_sink_event(self, ev_type: str, sink_num: int) -> None:
        if ev_type == "new":
            sid = self._resolve_sink_id()
            with self._lock:
                if sid is not None and sid != self._sink_id:
                    self._sink_id = sid
                    self._last_clamp = None
            if sid == sink_num:
                self._sync_initial_from_android()
            return

        with self._lock:
            if self._android_sync_active or self._pending_android_apply is not None:
                return
            tracked_sid = self._sink_id
        if tracked_sid is None:
            tracked_sid = self._resolve_sink_id()
            with self._lock:
                self._sink_id = tracked_sid
        if tracked_sid is None or sink_num != tracked_sid:
            return

        cur = self._read_sink_state()
        if cur is None:
            return
        sid, pct, muted = cur
        self._apply_unity_clamp(sid, pct, muted)

        now = time.monotonic()
        with self._lock:
            if self._android_sync_active or self._pending_android_apply is not None:
                return
            if (
                (now - self._android_sync_done_ts) < 1.2
                and self._matches_recent_android_target_locked(now, pct, muted)
            ):
                self._last_linux_state = (pct, muted)
                return
            if self._last_linux_state == (pct, muted):
                return
            self._last_linux_state = (pct, muted)
        self._enqueue_linux_to_android(pct, muted)

    def _subscribe_loop(self) -> None:
        ev_re = re.compile(r"Event '(new|change|remove)' on sink #(\d+)")
        while not self._stop.is_set():
            proc: subprocess.Popen[str] | None = None
            try:
                self._sync_initial_from_android()
                proc = subprocess.Popen(
                    ["pactl", "subscribe"],
                    stdout=subprocess.PIPE,
                    stderr=subprocess.DEVNULL,
                    text=True,
                    bufsize=1,
                    env=self._env,
                )
                with self._lock:
                    self._sub_proc = proc
                if proc.stdout is not None:
                    for raw_line in proc.stdout:
                        if self._stop.is_set():
                            break
                        m = ev_re.search(raw_line)
                        if not m:
                            continue
                        ev_type = m.group(1)
                        sink_num = int(m.group(2))
                        if ev_type == "remove":
                            with self._lock:
                                if self._sink_id == sink_num:
                                    self._sink_id = None
                                    self._last_clamp = None
                        else:
                            self._handle_sink_event(ev_type, sink_num)
            except Exception:
                pass
            finally:
                with self._lock:
                    if self._sub_proc is proc:
                        self._sub_proc = None
                if proc is not None:
                    try:
                        if proc.poll() is None:
                            proc.terminate()
                            proc.wait(timeout=1.0)
                    except Exception:
                        try:
                            proc.kill()
                        except Exception:
                            pass
            if not self._stop.is_set():
                self._stop.wait(1.5)


def run_session_inhibit_helper() -> int:
    bus_addr = os.environ.get("DBUS_SESSION_BUS_ADDRESS", "unix:path=/tmp/xdg-runtime-droid/bus")
    sock_path = bus_addr[len("unix:path="):] if bus_addr.startswith("unix:path=") else ""

    parent_dead = threading.Event()
    loop_ref: list[GLib.MainLoop | None] = [None]
    brightness_ref: list[_KdeBrightnessBridge | None] = [None]
    volume_ref: list[_PipeWireVolumeBridge | None] = [None]

    def _on_parent_eof() -> None:
        parent_dead.set()
        loop_obj = loop_ref[0]
        if loop_obj is not None:
            GLib.idle_add(loop_obj.quit)

    def _on_parent_push(push_name: str, data: dict[str, Any]) -> None:
        if push_name == "brightness_state":
            br = brightness_ref[0]
            if br is not None:
                GLib.idle_add(br.apply_state, data, "", "")
        elif push_name == "volume_state":
            vol = volume_ref[0]
            if vol is not None:
                vol.apply_android_state(data)

    pipe_client = _ParentPipeClient(_on_parent_push, _on_parent_eof)
    pipe_client.start()

    conn: Gio.DBusConnection | None = None
    while not parent_dead.is_set():
        if not sock_path or os.path.exists(sock_path):
            try:
                conn = Gio.DBusConnection.new_for_address_sync(
                    bus_addr,
                    Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT
                    | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
                    None,
                    None,
                )
                break
            except Exception:
                conn = None
        parent_dead.wait(1.0)

    if conn is None or parent_dead.is_set():
        return 0

    loop = GLib.MainLoop()
    loop_ref[0] = loop
    if parent_dead.is_set() or conn.is_closed():
        return 0
    conn.connect("closed", lambda *_a: loop.quit())

    helper_executor = ThreadPoolExecutor(max_workers=4, thread_name_prefix="session-rpc")
    brightness_bridge = _KdeBrightnessBridge(conn, pipe_client, helper_executor)
    brightness_ref[0] = brightness_bridge
    brightness_bridge.start()

    volume_bridge = _PipeWireVolumeBridge(pipe_client, helper_executor, parent_dead)
    volume_ref[0] = volume_bridge
    volume_bridge.start()

    cookies: dict[int, str] = {}
    next_cookie = 1
    inhibit_timer_id: list[int] = [0]
    node_info = Gio.DBusNodeInfo.new_for_xml(SCREENSAVER_XML)
    iface_info = node_info.lookup_interface("org.freedesktop.ScreenSaver")

    def _tick_inhibit_keepalive() -> bool:
        if parent_dead.is_set() or conn.is_closed():
            inhibit_timer_id[0] = 0
            loop.quit()
            return False
        if not cookies:
            inhibit_timer_id[0] = 0
            return False
        if not pipe_client.send_raw_line("KEEPALIVE"):
            inhibit_timer_id[0] = 0
            loop.quit()
            return False
        return True

    def _sync_inhibit_timer() -> None:
        if cookies and inhibit_timer_id[0] == 0:
            inhibit_timer_id[0] = GLib.timeout_add_seconds(30, _tick_inhibit_keepalive)
        elif not cookies and inhibit_timer_id[0] != 0:
            GLib.source_remove(inhibit_timer_id[0])
            inhibit_timer_id[0] = 0

    def _on_method_call(
        _connection: Gio.DBusConnection,
        sender: str,
        _object_path: str,
        _interface_name: str,
        method_name: str,
        parameters: GLib.Variant,
        invocation: Gio.DBusMethodInvocation,
    ) -> None:
        nonlocal next_cookie
        if method_name == "Inhibit":
            cookie = next_cookie
            next_cookie += 1
            cookies[cookie] = sender
            _sync_inhibit_timer()
            if not pipe_client.send_raw_line("KEEPALIVE"):
                loop.quit()
            invocation.return_value(GLib.Variant("(u)", (cookie,)))
        elif method_name == "UnInhibit":
            (cookie,) = parameters.unpack()
            cookies.pop(int(cookie), None)
            _sync_inhibit_timer()
            invocation.return_value(None)
        elif method_name == "GetActive":
            invocation.return_value(GLib.Variant("(b)", (False,)))
        elif method_name == "GetSessionIdleTime":
            invocation.return_value(GLib.Variant("(u)", (0,)))
        elif method_name == "SimulateUserActivity":
            if not pipe_client.send_raw_line("ACTIVITY"):
                loop.quit()
            invocation.return_value(None)
        else:
            invocation.return_error_literal(
                Gio.dbus_error_quark(),
                Gio.DBusError.UNKNOWN_METHOD,
                f"Unknown method: {method_name}",
            )

    def _on_name_owner_changed(
        _connection: Gio.DBusConnection,
        _sender: str,
        _object_path: str,
        _interface_name: str,
        _signal_name: str,
        parameters: GLib.Variant,
    ) -> None:
        name, _old_owner, new_owner = parameters.unpack()
        if new_owner == "":
            stale = [c for c, owner in cookies.items() if owner == name]
            for c in stale:
                cookies.pop(c, None)
            _sync_inhibit_timer()
        elif name == "org.kde.kglobalaccel" and new_owner != "":
            helper_executor.submit(brightness_bridge.setup_kglobalaccel_shortcuts)

    reg_ids: list[int] = []
    for obj_path in ("/ScreenSaver", "/org/freedesktop/ScreenSaver"):
        reg_id = conn.register_object(
            obj_path,
            iface_info,
            _on_method_call,
            None,
            None,
        )
        reg_ids.append(reg_id)

    sub_id = conn.signal_subscribe(
        "org.freedesktop.DBus",
        "org.freedesktop.DBus",
        "NameOwnerChanged",
        "/org/freedesktop/DBus",
        None,
        Gio.DBusSignalFlags.NONE,
        _on_name_owner_changed,
    )

    try:
        conn.call_sync(
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            "org.freedesktop.DBus",
            "RequestName",
            GLib.Variant("(su)", ("org.freedesktop.ScreenSaver", 0x4)),
            GLib.VariantType("(u)"),
            Gio.DBusCallFlags.NONE,
            2000,
            None,
        )
    except Exception:
        pass

    def _sig_handler(*_a: Any) -> None:
        loop.quit()

    signal.signal(signal.SIGTERM, _sig_handler)
    signal.signal(signal.SIGINT, _sig_handler)

    try:
        loop.run()
    finally:
        parent_dead.set()
        volume_bridge.stop()
        brightness_bridge.stop()
        if inhibit_timer_id[0] != 0:
            GLib.source_remove(inhibit_timer_id[0])
            inhibit_timer_id[0] = 0
        conn.signal_unsubscribe(sub_id)
        for reg_id in reg_ids:
            conn.unregister_object(reg_id)
        helper_executor.shutdown(wait=False)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Sheng Debian D-Bus bridges")
    parser.add_argument("--socket", default=DEFAULT_SYSCTRL_SOCK, help="Path to sysctrl AF_UNIX socket")
    parser.add_argument("--verbose", action="store_true", help="Enable debug logging")
    parser.add_argument("--session-helper", action="store_true", help="Internal uid=1000 session D-Bus inhibit helper")
    args = parser.parse_args()

    if args.session_helper:
        return run_session_inhibit_helper()

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s [%(name)s] %(message)s",
    )

    loop = GLib.MainLoop()
    runner = BridgeRunner(args.socket)

    def _sig_handler(*_a: Any) -> None:
        LOG.info("Stopping D-Bus bridge")
        loop.quit()

    signal.signal(signal.SIGTERM, _sig_handler)
    signal.signal(signal.SIGINT, _sig_handler)

    runner.start()
    try:
        loop.run()
    finally:
        runner.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
