#!/usr/bin/env python3
"""Minimal org.freedesktop.login1 D-Bus service for non-systemd PID 1.

Enables Denial's native Power Menu (Reboot / PowerOff), session lock, and
logind Inhibit / LidClosed queries cleanly.
"""
import ctypes
import os
import subprocess
import threading
import time
import uuid

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

LINUX_REBOOT_CMD_RESTART = 0x01234567
LINUX_REBOOT_CMD_POWER_OFF = 0x4321FEDC
SESSION_PATH = "/org/freedesktop/login1/session/auto"
USER_PATH = "/org/freedesktop/login1/user/_1000"
HOST_UID = 1000
HOST_USER = "droidloom"


def _do_sys_reboot(cmd):
    time.sleep(0.35)
    try:
        os.sync()
        if os.path.ismount("/tf"):
            subprocess.run(
                ["umount", "/tf"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=3,
            )
        os.sync()
    except Exception:
        pass
    libc = ctypes.CDLL("libc.so.6")
    libc.reboot(cmd)


class Login1Session(dbus.service.Object):
    IFACE = "org.freedesktop.login1.Session"
    PROPS_IFACE = "org.freedesktop.DBus.Properties"

    def __init__(self, bus, path=SESSION_PATH):
        super().__init__(bus, path)
        self._props = {
            "Id": dbus.String("auto"),
            "Active": dbus.Boolean(True),
            "LockedHint": dbus.Boolean(False),
            "State": dbus.String("active"),
            "Type": dbus.String("wayland"),
            "Class": dbus.String("user"),
        }

    def _set_locked(self, locked):
        locked = bool(locked)
        self._props["LockedHint"] = dbus.Boolean(locked)
        self.PropertiesChanged(
            self.IFACE,
            dbus.Dictionary({"LockedHint": dbus.Boolean(locked)}, signature="sv"),
            dbus.Array([], signature="s"),
        )

    @dbus.service.method(IFACE, in_signature="b", out_signature="")
    def SetLockedHint(self, locked):
        self._set_locked(locked)

    @dbus.service.method(IFACE, in_signature="", out_signature="")
    def Lock(self):
        self._set_locked(True)
        self.LockSignal()

    @dbus.service.method(IFACE, in_signature="", out_signature="")
    def Unlock(self):
        self._set_locked(False)
        self.UnlockSignal()

    @dbus.service.signal(PROPS_IFACE, signature="sa{sv}as")
    def PropertiesChanged(self, interface_name, changed_properties, invalidated_properties):
        pass

    @dbus.service.method(IFACE, in_signature="ssu", out_signature="")
    def SetBrightness(self, subsystem, name, brightness):
        if subsystem not in ("backlight", "leds") or "/" in name or ".." in name:
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", "Invalid device")
        path = f"/sys/class/{subsystem}/{name}/brightness"
        with open(path, "w") as f:
            f.write(f"{int(brightness)}\n")

    @dbus.service.method(IFACE, in_signature="", out_signature="")
    def Terminate(self):
        pass

    @dbus.service.signal(IFACE, signature="", path_keyword=None)
    def LockSignal(self):
        pass

    @dbus.service.signal(IFACE, signature="", path_keyword=None)
    def UnlockSignal(self):
        pass

    @dbus.service.method(PROPS_IFACE, in_signature="ss", out_signature="v")
    def Get(self, iface, prop):
        if iface == self.IFACE and prop in self._props:
            return self._props[prop]
        raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"Unknown property {prop}")

    @dbus.service.method(PROPS_IFACE, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if iface == self.IFACE:
            return dbus.Dictionary(self._props, signature="sv")
        return dbus.Dictionary({}, signature="sv")


class Login1User(dbus.service.Object):
    IFACE = "org.freedesktop.login1.User"
    PROPS_IFACE = "org.freedesktop.DBus.Properties"

    def __init__(self, bus, path=USER_PATH):
        super().__init__(bus, path)
        self._props = {
            "Uid": dbus.UInt32(HOST_UID),
            "Name": dbus.String(HOST_USER),
            "State": dbus.String("active"),
            "Display": dbus.Struct(
                (dbus.String("auto"), dbus.ObjectPath(SESSION_PATH)),
                signature="so",
            ),
            "Sessions": dbus.Array(
                [dbus.Struct((dbus.String("auto"), dbus.ObjectPath(SESSION_PATH)), signature="so")],
                signature="(so)",
            ),
            "Linger": dbus.Boolean(False),
        }

    @dbus.service.method(PROPS_IFACE, in_signature="ss", out_signature="v")
    def Get(self, iface, prop):
        if iface == self.IFACE and prop in self._props:
            return self._props[prop]
        raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"Unknown property {prop}")

    @dbus.service.method(PROPS_IFACE, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if iface == self.IFACE:
            return dbus.Dictionary(self._props, signature="sv")
        return dbus.Dictionary({}, signature="sv")


class Login1Manager(dbus.service.Object):
    IFACE = "org.freedesktop.login1.Manager"
    PROPS_IFACE = "org.freedesktop.DBus.Properties"

    def __init__(self, bus, path="/org/freedesktop/login1"):
        super().__init__(bus, path)
        self._inhibitors = []
        self._props = {
            "LidClosed": dbus.Boolean(False),
            "BlockInhibited": dbus.String(""),
            "DelayInhibited": dbus.String(""),
            "PreparingForShutdown": dbus.Boolean(False),
            "PreparingForSleep": dbus.Boolean(False),
        }

    @dbus.service.method(IFACE, in_signature="s", out_signature="o")
    def GetSession(self, session_id):
        return dbus.ObjectPath(SESSION_PATH)

    @dbus.service.method(IFACE, in_signature="u", out_signature="o")
    def GetSessionByPID(self, pid):
        return dbus.ObjectPath(SESSION_PATH)

    @dbus.service.method(IFACE, in_signature="u", out_signature="o")
    def GetUser(self, uid):
        if int(uid) != HOST_UID:
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"Unknown user {uid}")
        return dbus.ObjectPath(USER_PATH)

    @dbus.service.method(IFACE, in_signature="b", out_signature="")
    def Reboot(self, interactive):
        _log(f"Reboot requested (interactive={bool(interactive)})")
        self._props["PreparingForShutdown"] = dbus.Boolean(True)
        self.PrepareForShutdown(True)
        threading.Thread(target=_do_sys_reboot, args=(LINUX_REBOOT_CMD_RESTART,), daemon=True).start()

    @dbus.service.method(IFACE, in_signature="b", out_signature="")
    def PowerOff(self, interactive):
        _log(f"PowerOff requested (interactive={bool(interactive)})")
        self._props["PreparingForShutdown"] = dbus.Boolean(True)
        self.PrepareForShutdown(True)
        threading.Thread(target=_do_sys_reboot, args=(LINUX_REBOOT_CMD_POWER_OFF,), daemon=True).start()

    @dbus.service.method(IFACE, in_signature="b", out_signature="")
    def Halt(self, interactive):
        self.PowerOff(interactive)

    @dbus.service.method(IFACE, in_signature="b", out_signature="")
    def Suspend(self, interactive):
        pass

    @dbus.service.method(IFACE, in_signature="b", out_signature="")
    def Hibernate(self, interactive):
        pass

    @dbus.service.method(IFACE, in_signature="", out_signature="s")
    def CanReboot(self):
        return "yes"

    @dbus.service.method(IFACE, in_signature="", out_signature="s")
    def CanPowerOff(self):
        return "yes"

    @dbus.service.method(IFACE, in_signature="", out_signature="s")
    def CanHalt(self):
        return "yes"

    @dbus.service.method(IFACE, in_signature="", out_signature="s")
    def CanSuspend(self):
        return "no"

    @dbus.service.method(IFACE, in_signature="", out_signature="s")
    def CanHibernate(self):
        return "no"

    @dbus.service.method(IFACE, in_signature="", out_signature="s")
    def CanHybridSleep(self):
        return "no"

    @dbus.service.method(IFACE, in_signature="", out_signature="s")
    def CanSuspendThenHibernate(self):
        return "no"

    @dbus.service.method(IFACE, in_signature="", out_signature="a(ssssuu)")
    def ListInhibitors(self):
        return dbus.Array([], signature="(ssssuu)")

    @dbus.service.method(IFACE, in_signature="ssss", out_signature="h")
    def Inhibit(self, what, who, why, mode):
        r, w = os.pipe()
        self._inhibitors.append(r)
        if len(self._inhibitors) > 32:
            old = self._inhibitors.pop(0)
            try:
                os.close(old)
            except OSError:
                pass
        fd = dbus.types.UnixFd(w)
        os.close(w)
        return fd

    @dbus.service.signal(IFACE, signature="b")
    def PrepareForShutdown(self, start):
        pass

    @dbus.service.signal(IFACE, signature="b")
    def PrepareForSleep(self, start):
        pass

    @dbus.service.method(PROPS_IFACE, in_signature="ss", out_signature="v")
    def Get(self, iface, prop):
        if iface == self.IFACE and prop in self._props:
            return self._props[prop]
        raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"Unknown property {prop}")

    @dbus.service.method(PROPS_IFACE, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if iface == self.IFACE:
            return dbus.Dictionary(self._props, signature="sv")
        return dbus.Dictionary({}, signature="sv")


DROIDLOOM_UNIT = "droidloom.service"
DROIDLOOM_UNIT_PATH = "/org/freedesktop/systemd1/unit/droidloom_2eservice"
DROIDLOOM_START_SCRIPT = "/usr/local/bin/droidloom-start"
DROIDLOOM_PROC_REGEX = r"^/usr/bin/(droidloomd|droidloom-wayland|droidloom-audio|droidloom-devices|droidloom-applications|droidloomctl)( |$)"


def _log(msg):
    ts = time.strftime("%Y-%m-%d %H:%M:%S")
    print(f"[{ts}] minilogind: {msg}", flush=True)


def _droidloom_is_running():
    try:
        r = subprocess.run(
            ["pgrep", "-x", "droidloomd"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=3,
        )
        return r.returncode == 0
    except Exception:
        return False


def _stop_droidloom():
    _log("stopping droidloom cell and daemons")
    try:
        subprocess.run(
            [
                "setpriv", "--reuid=1000", "--regid=1000", "--init-groups",
                "env", "HOME=/home/droidloom", "XDG_RUNTIME_DIR=/run/user/1000",
                "/usr/bin/droidloomctl", "stop", "--cell",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=25,
        )
    except Exception as e:
        _log(f"droidloomctl stop --cell warning: {e}")
    try:
        subprocess.run(
            ["pkill", "-f", DROIDLOOM_PROC_REGEX],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=3,
        )
    except Exception as e:
        _log(f"pkill warning: {e}")
    time.sleep(0.8)
    try:
        subprocess.run(
            ["pkill", "-9", "-f", DROIDLOOM_PROC_REGEX],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=3,
        )
    except Exception:
        pass
    try:
        if os.path.exists("/run/droidloom/control.sock"):
            os.unlink("/run/droidloom/control.sock")
    except OSError:
        pass
    time.sleep(0.3)


class Systemd1Unit(dbus.service.Object):
    IFACE = "org.freedesktop.systemd1.Unit"
    PROPS_IFACE = "org.freedesktop.DBus.Properties"

    def __init__(self, bus, manager, path=DROIDLOOM_UNIT_PATH):
        super().__init__(bus, path)
        self._mgr = manager
        self._state = "active" if _droidloom_is_running() else "inactive"
        self._sub = "running" if self._state == "active" else "dead"
        self._invocation_id = uuid.uuid4().bytes if self._state == "active" else b"\x00" * 16

    def refresh(self):
        if self._state in ("activating", "deactivating"):
            return
        running = _droidloom_is_running()
        if running and self._state != "active":
            self._state = "active"
            self._sub = "running"
            if self._invocation_id == b"\x00" * 16:
                self._invocation_id = uuid.uuid4().bytes
        elif not running and self._state == "active":
            self._state = "inactive"
            self._sub = "dead"

    def set_state(self, state, sub, new_invocation=False):
        self._state = state
        self._sub = sub
        if new_invocation:
            self._invocation_id = uuid.uuid4().bytes
        changed = {
            "ActiveState": dbus.String(self._state),
            "SubState": dbus.String(self._sub),
            "InvocationID": dbus.ByteArray(self._invocation_id),
        }
        GLib.idle_add(self._emit_changed, changed)

    def _emit_changed(self, changed):
        try:
            self.PropertiesChanged(
                self.IFACE,
                dbus.Dictionary(changed, signature="sv"),
                dbus.Array([], signature="s"),
            )
        except Exception:
            pass
        return False

    def _props_dict(self):
        self.refresh()
        return {
            "Id": dbus.String(DROIDLOOM_UNIT),
            "LoadState": dbus.String("loaded"),
            "ActiveState": dbus.String(self._state),
            "SubState": dbus.String(self._sub),
            "InvocationID": dbus.ByteArray(self._invocation_id),
            "UnitFileState": dbus.String("disabled"),
        }

    @dbus.service.signal(PROPS_IFACE, signature="sa{sv}as")
    def PropertiesChanged(self, interface_name, changed_properties, invalidated_properties):
        pass

    @dbus.service.method(PROPS_IFACE, in_signature="ss", out_signature="v")
    def Get(self, iface, prop):
        props = self._props_dict()
        if iface == self.IFACE and prop in props:
            return props[prop]
        raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"Unknown property {prop}")

    @dbus.service.method(PROPS_IFACE, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if iface == self.IFACE:
            return dbus.Dictionary(self._props_dict(), signature="sv")
        return dbus.Dictionary({}, signature="sv")


class Systemd1Manager(dbus.service.Object):
    IFACE = "org.freedesktop.systemd1.Manager"

    def __init__(self, bus, path="/org/freedesktop/systemd1"):
        super().__init__(bus, path)
        self._lock = threading.Lock()
        self._job_seq = 0
        self.unit = Systemd1Unit(bus, self)

    def _next_job(self):
        self._job_seq += 1
        jid = self._job_seq
        return jid, dbus.ObjectPath(f"/org/freedesktop/systemd1/job/{jid}")

    def _emit_job_removed(self, jid, job_path, unit, result):
        try:
            self.JobRemoved(dbus.UInt32(jid), job_path, dbus.String(unit), dbus.String(result))
        except Exception:
            pass
        return False

    def _check_unit(self, name):
        if str(name) != DROIDLOOM_UNIT:
            raise dbus.exceptions.DBusException(
                "org.freedesktop.systemd1.NoSuchUnit",
                f"Unit {name} not found.",
            )

    def _run_start(self, jid, job_path, do_stop=False):
        with self._lock:
            result = "done"
            try:
                _log(f"job {jid}: {'restart' if do_stop else 'start'} {DROIDLOOM_UNIT}")
                if do_stop:
                    self.unit.set_state("deactivating", "stop")
                    _stop_droidloom()
                self.unit.set_state("activating", "start", new_invocation=True)
                env = os.environ.copy()
                env.update({
                    "PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                    "HOME": "/root",
                    "XDG_RUNTIME_DIR": "/run/user/0",
                    "DBUS_SESSION_BUS_ADDRESS": "unix:path=/run/user/0/bus",
                    "WAYLAND_DISPLAY": "wayland-1",
                })
                r = subprocess.run(
                    ["/bin/sh", DROIDLOOM_START_SCRIPT],
                    env=env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                    timeout=120,
                )
                if r.returncode == 0 and _droidloom_is_running():
                    _log(f"job {jid}: {DROIDLOOM_UNIT} active")
                    self.unit.set_state("active", "running")
                else:
                    _log(f"job {jid}: {DROIDLOOM_UNIT} failed rc={r.returncode} tail={r.stdout[-400:]!r}")
                    self.unit.set_state("failed", "failed")
                    result = "failed"
            except Exception as e:
                _log(f"job {jid}: exception {e}")
                self.unit.set_state("failed", "failed")
                result = "failed"
            GLib.idle_add(self._emit_job_removed, jid, job_path, DROIDLOOM_UNIT, result)

    def _run_stop(self, jid, job_path):
        with self._lock:
            try:
                _log(f"job {jid}: stop {DROIDLOOM_UNIT}")
                self.unit.set_state("deactivating", "stop")
                _stop_droidloom()
                self.unit.set_state("inactive", "dead")
                result = "done"
            except Exception as e:
                _log(f"job {jid}: stop exception {e}")
                self.unit.set_state("failed", "failed")
                result = "failed"
            GLib.idle_add(self._emit_job_removed, jid, job_path, DROIDLOOM_UNIT, result)

    @dbus.service.method(IFACE, in_signature="s", out_signature="o")
    def GetUnit(self, name):
        self._check_unit(name)
        return dbus.ObjectPath(DROIDLOOM_UNIT_PATH)

    @dbus.service.method(IFACE, in_signature="ss", out_signature="o")
    def StartUnit(self, name, mode):
        self._check_unit(name)
        jid, job_path = self._next_job()
        threading.Thread(target=self._run_start, args=(jid, job_path, False), daemon=True).start()
        return job_path

    @dbus.service.method(IFACE, in_signature="ss", out_signature="o")
    def StopUnit(self, name, mode):
        self._check_unit(name)
        jid, job_path = self._next_job()
        threading.Thread(target=self._run_stop, args=(jid, job_path), daemon=True).start()
        return job_path

    @dbus.service.method(IFACE, in_signature="ss", out_signature="o")
    def RestartUnit(self, name, mode):
        self._check_unit(name)
        jid, job_path = self._next_job()
        threading.Thread(target=self._run_start, args=(jid, job_path, True), daemon=True).start()
        return job_path

    @dbus.service.method(IFACE, in_signature="s", out_signature="")
    def ResetFailedUnit(self, name):
        self._check_unit(name)
        if self.unit._state == "failed":
            self.unit.set_state("inactive", "dead")

    @dbus.service.method(IFACE, in_signature="", out_signature="")
    def Reload(self):
        pass

    @dbus.service.method(IFACE, in_signature="", out_signature="")
    def Subscribe(self):
        pass

    @dbus.service.signal(IFACE, signature="uoss")
    def JobRemoved(self, jid, job, unit, result):
        pass


class Timedate1Service(dbus.service.Object):
    IFACE = "org.freedesktop.timedate1"
    PROPS_IFACE = "org.freedesktop.DBus.Properties"

    def __init__(self, bus, path="/org/freedesktop/timedate1"):
        super().__init__(bus, path)
        self._ntp = False

    def _get_tz(self):
        try:
            if os.path.islink("/etc/localtime"):
                tgt = os.readlink("/etc/localtime")
                marker = "/usr/share/zoneinfo/"
                if marker in tgt:
                    return tgt.split(marker, 1)[1]
            if os.path.exists("/etc/timezone"):
                v = open("/etc/timezone").read().strip()
                if v:
                    return v
        except Exception:
            pass
        return "UTC"

    def _props_dict(self):
        now_us = int(time.time() * 1_000_000)
        return {
            "Timezone": dbus.String(self._get_tz()),
            "LocalRTC": dbus.Boolean(False),
            "CanNTP": dbus.Boolean(False),
            "NTP": dbus.Boolean(self._ntp),
            "NTPSynchronized": dbus.Boolean(False),
            "TimeUSec": dbus.UInt64(now_us),
            "RTCTimeUSec": dbus.UInt64(now_us),
        }

    def _emit_changed(self, changed):
        try:
            self.PropertiesChanged(
                self.IFACE,
                dbus.Dictionary(changed, signature="sv"),
                dbus.Array([], signature="s"),
            )
        except Exception:
            pass
        return False

    @dbus.service.signal(PROPS_IFACE, signature="sa{sv}as")
    def PropertiesChanged(self, interface_name, changed_properties, invalidated_properties):
        pass

    @dbus.service.method(IFACE, in_signature="sb", out_signature="")
    def SetTimezone(self, timezone, interactive):
        tz = str(timezone).strip()
        if not tz or ".." in tz or tz.startswith("/"):
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", "Invalid timezone")
        src = f"/usr/share/zoneinfo/{tz}"
        if not os.path.isfile(src):
            raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"Timezone not found: {tz}")
        if os.path.lexists("/etc/localtime"):
            os.unlink("/etc/localtime")
        os.symlink(src, "/etc/localtime")
        with open("/etc/timezone", "w") as f:
            f.write(tz + "\n")
        GLib.idle_add(self._emit_changed, {"Timezone": dbus.String(tz)})

    @dbus.service.method(IFACE, in_signature="xbb", out_signature="")
    def SetTime(self, usec_utc, relative, interactive):
        if relative:
            target = time.time() + int(usec_utc) / 1_000_000.0
        else:
            target = int(usec_utc) / 1_000_000.0
        subprocess.run(["date", "-u", "-s", f"@{int(target)}"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5)
        subprocess.run(["hwclock", "-w"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5)

    @dbus.service.method(IFACE, in_signature="bb", out_signature="")
    def SetNTP(self, use_ntp, interactive):
        self._ntp = bool(use_ntp)
        GLib.idle_add(self._emit_changed, {"NTP": dbus.Boolean(self._ntp)})

    @dbus.service.method(IFACE, in_signature="bbb", out_signature="")
    def SetLocalRTC(self, local_rtc, fix_system, interactive):
        pass

    @dbus.service.method(PROPS_IFACE, in_signature="ss", out_signature="v")
    def Get(self, iface, prop):
        props = self._props_dict()
        if iface == self.IFACE and prop in props:
            return props[prop]
        raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"Unknown property {prop}")

    @dbus.service.method(PROPS_IFACE, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if iface == self.IFACE:
            return dbus.Dictionary(self._props_dict(), signature="sv")
        return dbus.Dictionary({}, signature="sv")


class Locale1Service(dbus.service.Object):
    IFACE = "org.freedesktop.locale1"
    PROPS_IFACE = "org.freedesktop.DBus.Properties"

    def __init__(self, bus, path="/org/freedesktop/locale1"):
        super().__init__(bus, path)

    def _get_locales(self):
        out = []
        try:
            if os.path.exists("/etc/locale.conf"):
                for ln in open("/etc/locale.conf"):
                    ln = ln.strip()
                    if ln and not ln.startswith("#") and "=" in ln:
                        out.append(dbus.String(ln))
        except Exception:
            pass
        return dbus.Array(out, signature="s")

    def _props_dict(self):
        return {
            "Locale": self._get_locales(),
            "X11Layout": dbus.String("us"),
            "X11Model": dbus.String(""),
            "X11Variant": dbus.String(""),
            "X11Options": dbus.String(""),
            "VConsoleKeymap": dbus.String(""),
            "VConsoleKeymapToggle": dbus.String(""),
        }

    def _emit_changed(self, changed):
        try:
            self.PropertiesChanged(
                self.IFACE,
                dbus.Dictionary(changed, signature="sv"),
                dbus.Array([], signature="s"),
            )
        except Exception:
            pass
        return False

    @dbus.service.signal(PROPS_IFACE, signature="sa{sv}as")
    def PropertiesChanged(self, interface_name, changed_properties, invalidated_properties):
        pass

    @dbus.service.method(IFACE, in_signature="asb", out_signature="")
    def SetLocale(self, locale_list, interactive):
        lines = [str(x).strip() for x in locale_list if str(x).strip() and "=" in str(x)]
        with open("/etc/locale.conf", "w") as f:
            for ln in lines:
                f.write(ln + "\n")
        GLib.idle_add(self._emit_changed, {"Locale": dbus.Array([dbus.String(x) for x in lines], signature="s")})

    @dbus.service.method(PROPS_IFACE, in_signature="ss", out_signature="v")
    def Get(self, iface, prop):
        props = self._props_dict()
        if iface == self.IFACE and prop in props:
            return props[prop]
        raise dbus.exceptions.DBusException("org.freedesktop.DBus.Error.InvalidArgs", f"Unknown property {prop}")

    @dbus.service.method(PROPS_IFACE, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        if iface == self.IFACE:
            return dbus.Dictionary(self._props_dict(), signature="sv")
        return dbus.Dictionary({}, signature="sv")


def main():
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    name = dbus.service.BusName("org.freedesktop.login1", bus)
    mgr = Login1Manager(bus)
    sess = Login1Session(bus)
    user = Login1User(bus)
    kept = [name, mgr, sess, user]
    try:
        td_name = dbus.service.BusName("org.freedesktop.timedate1", bus)
        td = Timedate1Service(bus)
        kept.extend([td_name, td])
    except Exception as e:
        _log(f"timedate1 shim unavailable: {e}")
    try:
        loc_name = dbus.service.BusName("org.freedesktop.locale1", bus)
        loc = Locale1Service(bus)
        kept.extend([loc_name, loc])
    except Exception as e:
        _log(f"locale1 shim unavailable: {e}")
    try:
        sbus = dbus.SessionBus()
        sname = dbus.service.BusName("org.freedesktop.systemd1", sbus)
        smgr = Systemd1Manager(sbus)
        kept.extend([sname, smgr])
    except Exception as e:
        _log(f"systemd1 user-bus shim unavailable: {e}")
    _ = kept
    GLib.MainLoop().run()


if __name__ == "__main__":
    main()
