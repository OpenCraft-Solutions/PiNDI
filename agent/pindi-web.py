#!/usr/bin/python3
"""PiNDI web administration.

Two processes from this one file:
  - the front end (user pindi-web, ports 443/80): TLS, HTTP, pages, uploads. It reads the device's state
    but can't change it, and holds no secrets beyond the TLS key.
  - the broker (--broker, root, no network): sign-in (PAM), sessions and CSRF, and every change to the
    device, asked for over a local socket. A flaw in the exposed front end is then not a root compromise.

Small standard-library HTTPS server (port 443, self-signed or uploaded certificate; port 80 redirects pages):
  - login with the Pi's own user accounts (PAM, members of the sudo group)
  - per display output (detected by the player): enable/disable, NDI stream
    (default OUT_<serial>[_n]), source IP (default any), rotation, mirror, status
  - Inputs tab: detected USB capture devices and HDMI bridges on the camera connectors
    (set up there too, in config.txt), off until enabled
  - network: DHCP or static IP, with automatic rollback unless confirmed
  - Wi-Fi: off by default (hardware switched off in config.txt for a faster boot); on: one network, DHCP
  - change the login password, reboot
  - configuration guard (--guard, and every minute in the broker): verified copies of config.txt, cmdline.txt and
    /etc/default/pindi, put back if the file on the card is damaged or changed by something other than PiNDI
"""
import base64
import contextlib
import ctypes
import ctypes.util
import fcntl
import grp
import hashlib
import html
import http.cookies
import http.server
import ipaddress
import json
import os
import pwd
import re
import secrets
import select
import socket
import shutil
import ssl
import subprocess
import socketserver
import struct
import sys
import tarfile
import tempfile
import threading
import traceback
import time
import urllib.parse

PORT = int(os.environ.get("PINDI_WEB_PORT", "443"))  # HTTPS
HTTP_PORT = int(os.environ.get("PINDI_WEB_HTTP_PORT", "80"))  # only redirects to HTTPS
TLS_DIR = "/etc/pindi/tls"
MAX_CONNECTIONS = 64  # at once; more are closed straight away
MAX_PER_ADDRESS = 8  # from one address: one misbehaving client can't lock everyone else out
REQUEST_TIMEOUT = 20  # seconds a connection may sit idle (TLS handshake, headers, body)
BODY_MAX = 65536
ENV_FILE = "/etc/default/pindi"
ENV_DEFAULTS = "/usr/share/pindi/pindi.conf"
VERSION_FILE = "/usr/share/pindi/version"
NDI_CONFIG = "/etc/pindi/ndi-config.v1.json"  # NDI_CONFIG_DIR=/etc/pindi in the player/sender units
NETWORK_FILE = "/etc/systemd/network/20-pindi-wired.network"
RUN_DIR = "/run/pindi"  # written by the player and sender (pindi-media): read here, never written by root
CTL_DIR = "/run/pindi-ctl"  # root-only (the broker): live switches and Identify for the player
WEB_RUN = "/run/pindi-web"  # the web front end's own: preview requests for the player
BROKER_DIR = "/run/pindi-webd"
BROKER_SOCK = BROKER_DIR + "/broker.sock"
WEB_USER = "pindi-web"  # the network-facing front end runs as this user
ADMIN_GROUP = "sudo"
MEDIA_GROUP = "pindi-media"  # pindi-player and pindi-sender run as this user
SESSION_TTL = 8 * 3600
ROLLBACK_SECONDS = 120


def log(msg):
    print(msg, flush=True)


# ---------------------------------------------------------------- PAM (via ctypes, no extra packages)

class _PamMessage(ctypes.Structure):
    _fields_ = [("msg_style", ctypes.c_int), ("msg", ctypes.c_char_p)]


class _PamResponse(ctypes.Structure):
    _fields_ = [("resp", ctypes.c_void_p), ("resp_retcode", ctypes.c_int)]


_CONV_FUNC = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_int,
    ctypes.POINTER(ctypes.POINTER(_PamMessage)),
    ctypes.POINTER(ctypes.POINTER(_PamResponse)),
    ctypes.c_void_p)


class _PamConv(ctypes.Structure):
    _fields_ = [("conv", _CONV_FUNC), ("appdata_ptr", ctypes.c_void_p)]


_libpam = ctypes.CDLL(ctypes.util.find_library("pam"))
_libc = ctypes.CDLL(ctypes.util.find_library("c"))
_libc.calloc.restype = ctypes.c_void_p
_libc.calloc.argtypes = [ctypes.c_size_t, ctypes.c_size_t]
_libc.strdup.restype = ctypes.c_void_p
_libc.strdup.argtypes = [ctypes.c_char_p]
_libpam.pam_start.argtypes = [ctypes.c_char_p, ctypes.c_char_p,
                              ctypes.POINTER(_PamConv), ctypes.POINTER(ctypes.c_void_p)]
_libpam.pam_authenticate.argtypes = [ctypes.c_void_p, ctypes.c_int]
_libpam.pam_acct_mgmt.argtypes = [ctypes.c_void_p, ctypes.c_int]
_libpam.pam_end.argtypes = [ctypes.c_void_p, ctypes.c_int]
_pam_lock = threading.Lock()
PAM_PROMPT_ECHO_OFF = 1


def check_password(user, password):
    """True if user/password is a valid login (same check as SSH)."""
    secret = password.encode()

    @_CONV_FUNC
    def conv(n, msgs, resp, _data):
        addr = _libc.calloc(n, ctypes.sizeof(_PamResponse))
        if not addr:
            return 5  # PAM_BUF_ERR
        replies = ctypes.cast(addr, ctypes.POINTER(_PamResponse))
        for i in range(n):
            if msgs[i].contents.msg_style == PAM_PROMPT_ECHO_OFF:
                replies[i].resp = _libc.strdup(secret)  # freed by PAM
        resp[0] = replies
        return 0

    handle = ctypes.c_void_p()
    conversation = _PamConv(conv, None)
    with _pam_lock:
        if _libpam.pam_start(b"pindi-web", user.encode(), ctypes.byref(conversation),
                             ctypes.byref(handle)) != 0:
            return False
        rc = _libpam.pam_authenticate(handle, 0)
        if rc == 0:
            rc = _libpam.pam_acct_mgmt(handle, 0)
        _libpam.pam_end(handle, rc)
    return rc == 0


def is_admin(user):
    try:
        entry = pwd.getpwnam(user)
        group = grp.getgrnam(ADMIN_GROUP)
    except KeyError:
        return False
    return user in group.gr_mem or entry.pw_gid == group.gr_gid


# ---------------------------------------------------------------- helpers

def run(*cmd, input=None):
    return subprocess.run(cmd, input=input, capture_output=True, text=True, timeout=30)


def write_atomic(path, text, mode=0o644, group=None):
    """Replace path with text, safely even if the power is cut right after (synced to the SD card).
    mode None: leave it to the file system (the FAT boot partition has no permissions).
    The temporary file gets a fresh random name and is created exclusively (O_EXCL), so a link planted
    under a predictable name can't redirect the write to another file."""
    fd, tmp = tempfile.mkstemp(prefix="." + os.path.basename(path) + ".", dir=os.path.dirname(path) or ".")
    try:
        with os.fdopen(fd, "w") as f:
            f.write(text)
            f.flush()
            os.fsync(f.fileno())
        if mode is not None:
            os.chmod(tmp, mode)
        if group:
            try:
                os.chown(tmp, 0, grp.getgrnam(group).gr_gid)
            except KeyError:
                pass  # not installed yet
        os.replace(tmp, path)
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise
    try:
        d = os.open(os.path.dirname(path) or ".", os.O_RDONLY)
        try:
            os.fsync(d)
        finally:
            os.close(d)
    except OSError:
        pass


def read_text(path, default=""):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return default


def later(seconds, fn, *args):
    """Run fn after the HTTP response has gone out."""
    t = threading.Timer(seconds, fn, args)
    t.daemon = True
    t.start()
    return t


def serial_number():
    s = read_text("/sys/firmware/devicetree/base/serial-number").strip("\x00\r\n ")
    return s or "unknown"


SERIAL = serial_number()
MODEL = read_text("/proc/device-tree/model").strip("\x00\r\n ") or "unknown"


# ---------------------------------------------------------------- /etc/default/pindi

_ENV_LINE = re.compile(r"^([A-Z_][A-Z0-9_]*)=(.*)$")


def read_env(text=None):
    """The settings (from the file, or from text)."""
    values = {}
    for line in (read_text(ENV_FILE) if text is None else text).splitlines():
        m = _ENV_LINE.match(line.strip())
        if not m:
            continue
        key, val = m.groups()
        if len(val) >= 2 and val[0] == val[-1] == '"':
            val = re.sub(r'\\(.)', r'\1', val[1:-1])
        values[key] = val
    return values


def write_env(updates):
    """Set (or remove, when empty) keys in the env file, keeping everything else, and make it the verified copy.
    The verified copy is the base when there is one: a change must not build on a damaged settings file."""
    with guard_lock():
        lines = guard_base(ENV_FILE).splitlines()
        keep = [l for l in lines if not any(l.strip().startswith(k + "=") for k in updates)]
        for key, val in updates.items():
            if val:
                keep.append('%s="%s"' % (key, val.replace("\\", "\\\\").replace('"', '\\"')))
        text = "\n".join(keep) + "\n"
        write_atomic(ENV_FILE, text)
        if not guard_save(ENV_FILE, text.encode("utf-8")):
            raise GuardError("The settings were not stored correctly on the memory card (they did not read back as "
                             "written). Try again; if it keeps happening, replace the card.")


# ---------------------------------------------------------------- configuration guard

# Verified copies of the configuration, on the root file system (ext4: another partition than the FAT boot
# partition). A file that is damaged (an SD card that lost a write, a FAT file left empty by a power cut) or
# was changed by something other than PiNDI is put back from its copy: at boot (pindi-guard.service, which
# reboots once if a boot file was put back, since the firmware has already read it) and every minute by the
# broker (which restarts the player and sender if the settings were put back). A copy is only replaced by
# guard_save(), after a change PiNDI made: the file as read back from the card must be exactly what was
# written, and the new copy must read back correctly before it replaces the old one. PiNDI's edits start
# from the verified copy. Writers hold guard_lock() from their write to guard_save(), so the check never takes
# a change in progress for a foreign one. Keep a manual edit with: pindi-web.py --guard save
GUARD_DIR = "/var/lib/pindi/guard"
GUARD_LOCK = "/run/pindi-guard.lock"
GUARD_STATUS = "/var/lib/pindi/guard.status"  # readable by the front end: the last restores, for the System card
GUARD_REBOOTS = GUARD_DIR + "/reboots"  # times of the reboots after a restore (at most 2 an hour: no loop)
# Files put back whose read-back has not succeeded yet, with "1" when a reboot is owed for them: the restart or
# reboot follows once a later check reads them back intact.
GUARD_PENDING = GUARD_DIR + "/pending"
_guard_held = threading.local()


class GuardError(Exception):
    """A change that did not read back from the card as written: the action reports it instead of success."""


@contextlib.contextmanager
def guard_lock():
    """The guard's lock (root only; re-entrant within a thread). install.sh takes it too while it writes, and
    sets PINDI_GUARD_LOCKED for the save it runs while holding it."""
    if getattr(_guard_held, "n", 0) or os.environ.get("PINDI_GUARD_LOCKED") == "1":
        _guard_held.n = getattr(_guard_held, "n", 0) + 1
        try:
            yield
        finally:
            _guard_held.n -= 1
        return
    # Root only: anyone who can open it could hold the lock and stall every check and settings change.
    with os.fdopen(os.open(GUARD_LOCK, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600), "a") as f:
        os.fchmod(f.fileno(), 0o600)
        fcntl.flock(f, fcntl.LOCK_EX)
        _guard_held.n = 1
        try:
            yield
        finally:
            _guard_held.n = 0
            fcntl.flock(f, fcntl.LOCK_UN)


def guard_files():
    """(path, kind): "boot" files take effect at the next boot, "settings" when the player restarts."""
    return [(CONFIG_TXT, "boot"), (CMDLINE_TXT, "boot"), (ENV_FILE, "settings")]


def _guard_copy(path):
    """The copy's file: "sha256 <hex>" on the first line, then the content - one file, so a power cut can't
    leave a copy without its matching checksum."""
    return os.path.join(GUARD_DIR, path.strip("/").replace("/", "_") + ".copy")


def read_card(path):
    """The file as stored on the card, not as cached: flushed, its cached pages dropped, read again. None if
    it can't be read."""
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError:
        return None
    try:
        os.fsync(fd)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        chunks = []
        while True:
            b = os.read(fd, 65536)
            if not b:
                return b"".join(chunks)
            chunks.append(b)
    except OSError:
        return None
    finally:
        os.close(fd)


def write_bytes(path, data, mode):
    """Replace path with data: a temporary file next to it, flushed, renamed over it, the directory flushed.
    mode None: the FAT boot partition (no permissions)."""
    d = os.path.dirname(path)
    fd, tmp = tempfile.mkstemp(prefix="." + os.path.basename(path) + ".", dir=d)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        if mode is not None:
            os.chmod(tmp, mode)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.remove(tmp)
        except OSError:
            pass
        raise
    dfd = os.open(d, os.O_RDONLY)
    try:
        os.fsync(dfd)
    finally:
        os.close(dfd)


def guard_valid(path, data):
    """Content this file can be used with: not empty, text, and complete as PiNDI writes it."""
    if not data or b"\0" in data:
        return False
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        return False
    if path == CONFIG_TXT:
        return "\n# --- PiNDI begin ---\n" in "\n" + text and "\n# --- PiNDI end ---" in text
    if path == CMDLINE_TXT:
        return "root=" in text and text.strip().count("\n") == 0
    if path == ENV_FILE:
        lines = [l.strip() for l in text.splitlines()]
        return all(_ENV_LINE.match(l) for l in lines if l and not l.startswith("#"))
    return True


def _guard_unpack(path, blob):
    """The content in a copy's file, if its checksum matches and it checks out; else None."""
    head, nl, data = (blob or b"").partition(b"\n")
    if not nl or head != b"sha256 " + hashlib.sha256(data).hexdigest().encode() or not guard_valid(path, data):
        return None
    return data


def _guard_load(path):
    """The verified copy of path, or None."""
    try:
        with open(_guard_copy(path), "rb") as f:
            return _guard_unpack(path, f.read())
    except OSError:
        return None


def guard_base(path):
    """The text a PiNDI edit of path starts from: its verified copy if there is one (never a damaged or foreign
    file), else the file (no copy yet). A damaged copy stops the edit: the file may be damaged too, and would
    become the new copy (see guard_check)."""
    copy = _guard_load(path)
    if copy is None and os.path.exists(_guard_copy(path)):
        raise GuardError("The verified copy of %s is damaged, so it can't be changed safely. Check the file, then "
                         "keep it over SSH with: sudo python3 /usr/local/lib/pindi/pindi-web.py --guard save %s"
                         % (path, path))
    return (copy if copy is not None else read_card(path) or b"").decode("utf-8", "replace")


def guard_save(path, expected=None):
    """After PiNDI wrote path: make it the new verified copy. The file as read back from the card must be exactly
    expected (what was written; None for a manual edit: it must only check out). The new copy is staged, read
    back from the card and verified before it replaces the previous one, which is kept if anything fails."""
    with guard_lock():
        data = read_card(path)
        if expected is not None and data != expected:
            log("guard: %s did not read back from the card as written; its copy is kept" % path)
            return False
        if data is None or not guard_valid(path, data):
            log("guard: %s does not check out as stored on the card; its copy is kept" % path)
            return False
        if _guard_load(path) == data:
            return True
        os.makedirs(GUARD_DIR, mode=0o700, exist_ok=True)
        copy = _guard_copy(path)
        blob = b"sha256 " + hashlib.sha256(data).hexdigest().encode() + b"\n" + data
        fd, staged = tempfile.mkstemp(prefix="." + os.path.basename(copy) + ".", dir=GUARD_DIR)
        try:
            with os.fdopen(fd, "wb") as f:
                f.write(blob)
                f.flush()
                os.fsync(f.fileno())
            if _guard_unpack(path, read_card(staged)) != data:
                log("guard: the new copy of %s did not read back correctly; the previous copy is kept" % path)
                return False
            os.replace(staged, copy)
        finally:
            if os.path.exists(staged):
                os.remove(staged)
        dfd = os.open(GUARD_DIR, os.O_RDONLY)
        try:
            os.fsync(dfd)
        finally:
            os.close(dfd)
        return _guard_load(path) == data


def guard_history():
    """The status file's lines (as text even if damaged: it must not stop a recovery or the System card)."""
    try:
        with open(GUARD_STATUS, "rb") as f:
            return f.read().decode("utf-8", "replace").splitlines()
    except OSError:
        return []


def _guard_status(lines):
    """The last restores (newest first, up to 20), for the System card."""
    old = [l for l in guard_history() if l.strip()]
    try:
        write_atomic(GUARD_STATUS, "\n".join((lines + old)[:20]) + "\n", 0o644)
    except (OSError, ValueError) as e:
        log("guard: cannot record the restore: %s" % e)


def _guard_pending(update=None):
    """The pending restores {path: "1" if a reboot is owed else "0"}; with update, replaced by it first."""
    if update is not None:
        try:
            write_atomic(GUARD_PENDING, "".join("%s\t%s\n" % kv for kv in sorted(update.items())), 0o600)
        except OSError as e:
            log("guard: cannot record the pending restores: %s" % e)
        return update
    try:
        with open(GUARD_PENDING, "rb") as f:
            lines = f.read().decode("utf-8", "replace").splitlines()
    except OSError:
        return {}
    return dict(l.split("\t", 1) for l in lines if l.count("\t") == 1)


def _guard_recent_reboots(now):
    """Times of the guard's reboots in the last hour (damaged entries skipped: they must not stop a reboot)."""
    try:
        with open(GUARD_REBOOTS, "rb") as f:
            history = f.read().decode("ascii", "replace").split()
    except OSError:
        history = []
    recent = []
    for x in history:
        try:
            t = float(x)
        except ValueError:
            continue
        # One "in the future" counts too: the clock went back (no real-time clock before NTP), and must not lift
        # the limit.
        if now - t < 3600:
            recent.append(t)
    return recent


def guard_check(boot=False, act=True):
    """Compare each file as stored on the card with its verified copy and put back a damaged or foreign one;
    then restart the player and sender (settings), or reboot (a boot file, at boot) - unless act is False
    (install.sh, before it edits the files). Files without a copy get one if they check out (the first run
    after an install). A file that can't be checked or put back (e.g. a read-only partition) is recorded, and
    the others are still checked. One put back without a successful read-back stays pending: its restart or
    reboot follows when a later check reads it back intact."""
    restored = []
    reboot_for = set()  # boot files whose repair the firmware has not read yet
    now = time.time()
    recent = _guard_recent_reboots(now)
    may_reboot = act and len(recent) < 2  # at most 2 an hour: no reboot loop
    with guard_lock():
        pending = _guard_pending()
        for path, kind in guard_files():
            try:
                copy = _guard_load(path)
                live = read_card(path)
                if copy is None:
                    if os.path.exists(_guard_copy(path)):
                        # The copy itself is damaged: the file is not trusted in its place (it may be damaged too,
                        # yet look complete). Reported (install.sh stops; the System card shows it) until it is
                        # checked and kept by hand with --guard save.
                        log("guard: the verified copy of %s is damaged: check the file, then keep it with "
                            "'pindi-web.py --guard save %s'" % (path, path))
                        restored.append((path, kind, "its verified copy is damaged", False))
                    elif live is not None and guard_valid(path, live):
                        guard_save(path)  # no copy yet (the first check after an install)
                    continue
                if live == copy:
                    if path in pending:  # put back earlier, but no restart or reboot followed yet: verified now
                        # Owed when put back at boot (no reboot followed); at boot the firmware has read it now.
                        owed = kind == "boot" and pending[path] == "1" and not boot
                        if owed and act and not may_reboot:
                            continue  # stays pending: the reboot follows once the limit allows it
                        restored.append((path, kind, "put back earlier, verified now", True))
                        if owed:
                            reboot_for.add(path)
                    continue
                why = ("damaged" if live is None or not guard_valid(path, live) else
                       "changed by something other than PiNDI")
            except OSError as e:
                log("guard: cannot check %s: %s" % (path, e))
                restored.append((path, kind, "unreadable", False))
                continue
            # Pending until read back intact (a failed read-back may still have written it).
            # A reboot is owed for a boot file put back at boot - or still owed from an earlier attempt there.
            owed = kind == "boot" and (boot or pending.get(path) == "1")
            pending[path] = "1" if owed else "0"
            _guard_pending(pending)
            if owed:
                reboot_for.add(path)
            try:
                write_bytes(path, copy, None if kind == "boot" else 0o644)
                ok = read_card(path) == copy
            except OSError as e:
                log("guard: cannot write %s: %s" % (path, e))
                ok = False
            log("guard: %s was %s: %s" % (path, why, "put back its verified copy" if ok else
                                          "putting back its copy failed"))
            restored.append((path, kind, why, ok))
        # The restart/reboot below is for those read back intact: no longer pending. The rest stay, and so do
        # boot files whose reboot the limit holds back (install.sh, act False, reboots by itself).
        done = {p for p, _, _, ok in restored if ok} - (reboot_for if act and not may_reboot else set())
        if done & set(pending):
            _guard_pending({p: v for p, v in pending.items() if p not in done})
    if not restored:
        return restored
    stamp = time.strftime("%Y-%m-%d %H:%M:%S")
    _guard_status(["%s\t%s\t%s\t%s" % (stamp, p, w, "restored" if ok else "restore failed")
                   for p, _, w, ok in restored])
    if not act:
        return restored
    if any(k == "settings" and ok for _, k, _, ok in restored):
        # At boot too: the player starts before this check (as early as possible, for the splash screen).
        run("systemctl", "--no-block", "restart", "pindi.service", "pindi-sender.service")
    if any(k == "boot" and ok and p in reboot_for for p, k, _, ok in restored):
        if not may_reboot:
            log("guard: a boot file was put back, but the device already rebooted twice for that in the last "
                "hour: not yet (the card may not keep what is written to it; retried when the hour is up)")
        else:
            write_atomic(GUARD_REBOOTS, " ".join("%.0f" % t for t in recent + [now]) + "\n", 0o600)
            log("guard: rebooting, so the firmware reads the repaired boot files")
            run("systemctl", "reboot")
    return restored


def guard_main(args):
    """pindi-web.py --guard check [--boot] | restore | save [file[=expected]...]: the boot check
    (pindi-guard.service); putting back damaged or foreign files without restarting anything (install.sh, before
    it edits them, so it starts from the verified state); saving the current files as the new copies (install.sh
    after it writes them, with the files holding exactly what it wrote; or, without, to keep a manual edit)."""
    if os.geteuid() != 0:
        print("run as root (sudo)", file=sys.stderr)
        return 1
    if args[:1] in (["check"], ["restore"]):
        restored = guard_check(boot="--boot" in args, act=args[0] == "check")
        # restore: install.sh must not go on to edit a file that is still damaged.
        return 1 if args[0] == "restore" and not all(ok for _, _, _, ok in restored) else 0
    if args[:1] == ["save"]:
        want = {}
        for a in args[1:] or [p for p, _ in guard_files()]:
            path, _, expected = a.partition("=")
            try:
                want[path] = open(expected, "rb").read() if expected else None
            except OSError as e:
                print("%s: %s" % (expected, e), file=sys.stderr)
                return 1
        paths = list(want)
        with guard_lock():  # all at once: the broker's check must not put back a file between two saves
            bad = [p for p in paths if not guard_save(p, want[p])]
        for p in paths:
            print("%s: %s" % (p, "copy failed - see the log" if p in bad else "copy saved and verified"))
        # Copies in the format of the first test builds (content and checksum in two files).
        for p, _ in guard_files():
            old = os.path.join(GUARD_DIR, p.strip("/").replace("/", "_"))
            for f in (old, old + ".sha256"):
                if os.path.isfile(f):
                    os.remove(f)
        return 1 if bad else 0
    print("usage: pindi-web.py --guard check [--boot] | save [file...]", file=sys.stderr)
    return 2


# ---------------------------------------------------------------- network

def ether_interfaces():
    out = []
    for name in sorted(os.listdir("/sys/class/net")):
        base = "/sys/class/net/" + name
        if name != "lo" and read_text(base + "/type").strip() == "1" and not os.path.exists(base + "/wireless"):
            out.append(name)
    return out


def wifi_interfaces():
    return sorted(n for n in os.listdir("/sys/class/net") if os.path.exists("/sys/class/net/%s/wireless" % n))


def live_network(wifi=True):
    """What the device is actually using right now: the wired address, else (wifi) the Wi-Fi one."""
    info = {"iface": "", "address": "", "prefix": "", "gateway": "", "dns": []}
    found = {}
    for line in run("ip", "-4", "-o", "addr", "show", "scope", "global").stdout.splitlines():
        parts = line.split()
        if len(parts) >= 4:
            found.setdefault(parts[1], parts[3])
    for name in ether_interfaces() + (wifi_interfaces() if wifi else []):
        if name in found:
            info["iface"] = name
            info["address"], _, info["prefix"] = found[name].partition("/")
            break
    m = re.search(r"default via (\S+)", run("ip", "-4", "route", "show", "default", "dev", info["iface"]).stdout
                  if info["iface"] else "")
    if m:
        info["gateway"] = m.group(1)
    for line in read_text("/run/systemd/resolve/resolv.conf").splitlines():
        if line.startswith("nameserver "):
            info["dns"].append(line.split()[1])
    return info


def read_network_config():
    cfg = {"dhcp": True, "address": "", "prefix": "", "gateway": "", "dns": [], "ntp": []}
    for line in read_text(NETWORK_FILE).splitlines():
        key, _, val = line.strip().partition("=")
        if key == "Address":
            cfg["dhcp"] = False
            cfg["address"], _, cfg["prefix"] = val.partition("/")
        elif key == "Gateway":
            cfg["gateway"] = val
        elif key == "DNS":
            cfg["dns"] += val.split()
        elif key == "NTP":
            cfg["ntp"] += val.split()
    return cfg


def render_network_config(dhcp, iface=None, gateway="", dns=(), ntp=()):
    text = "# Written by the PiNDI web interface.\n[Match]\nType=ether\n\n[Network]\n"
    for server in ntp:
        text += "NTP=%s\n" % server
    if dhcp:
        return text + "DHCP=yes\n\n[DHCPv4]\nClientIdentifier=mac\n"
    text += "Address=%s\n" % iface.with_prefixlen
    if gateway:
        text += "Gateway=%s\n" % gateway
    for d in dns:
        text += "DNS=%s\n" % d
    return text


def apply_network():
    run("networkctl", "reload")
    for name in ether_interfaces():
        run("networkctl", "reconfigure", name)


class NetworkChange:
    """A network change that reverts itself unless confirmed in time."""

    def __init__(self):
        self.lock = threading.Lock()
        self.old_text = None
        self.deadline = 0
        self.timer = None
        self.target = ""

    def pending(self):
        with self.lock:
            return self.old_text is not None

    def seconds_left(self):
        return max(0, int(self.deadline - time.time()))

    def apply(self, new_text, target):
        with self.lock:
            if self.old_text is None:
                self.old_text = read_text(NETWORK_FILE)
            if self.timer:
                self.timer.cancel()
            self.target = target
            write_atomic(NETWORK_FILE, new_text)
            self.deadline = time.time() + ROLLBACK_SECONDS
            self.timer = later(ROLLBACK_SECONDS, self.revert)
        log("network: new settings written, applying (%s)" % target)
        later(1.5, apply_network)

    def confirm(self):
        with self.lock:
            if self.timer:
                self.timer.cancel()
            self.old_text = None
            self.timer = None
        log("network: settings confirmed")

    def revert(self):
        with self.lock:
            if self.old_text is None:
                return
            write_atomic(NETWORK_FILE, self.old_text)
            self.old_text = None
            self.timer = None
        log("network: not confirmed in time, reverting")
        apply_network()


NET = NetworkChange()


# ---------------------------------------------------------------- Wi-Fi (off by default: faster boot)

WIFI_IFACE = "wlan0"
WIFI_CONF = "/etc/wpa_supplicant/wpa_supplicant-%s.conf" % WIFI_IFACE
WIFI_NETWORK_FILE = "/etc/systemd/network/25-pindi-wifi.network"
WIFI_UNIT = "wpa_supplicant@%s.service" % WIFI_IFACE
# wpa_supplicant starts when the interface appears, so a Pi without Wi-Fi never waits for it at boot.
# install.sh checks this link too, to keep the Wi-Fi hardware switched on in config.txt.
WIFI_WANTS = "/etc/systemd/system/sys-subsystem-net-devices-%s.device.wants/%s" % (WIFI_IFACE, WIFI_UNIT)
WIFI_DROPIN = "/etc/systemd/system/%s.d/pindi.conf" % WIFI_UNIT
# The boot partition: recognised by its mount, not by config.txt (which the configuration guard may have to put
# back when it is missing).
BOOT_DIR = ("/boot/firmware" if os.path.ismount("/boot/firmware") or os.path.exists("/boot/firmware/config.txt")
            else "/boot")
CONFIG_TXT = BOOT_DIR + "/config.txt"
CMDLINE_TXT = BOOT_DIR + "/cmdline.txt"
_scan = {"t": 0, "ssids": []}


def wifi_enabled():
    return os.path.islink(WIFI_WANTS)


def wifi_present():
    return os.path.exists("/sys/class/net/" + WIFI_IFACE)


def countries():
    """[(code, name)] from tzdata."""
    out = []
    for line in read_text("/usr/share/zoneinfo/iso3166.tab").splitlines():
        code, _, name = line.partition("\t")
        if len(code) == 2 and not line.startswith("#"):
            out.append((code, name))
    return sorted(out, key=lambda c: c[1])


def timezone_country():
    """Country of the configured time zone: a good guess for the Wi-Fi regulatory domain."""
    tz = current_timezone()
    for line in read_text("/usr/share/zoneinfo/zone.tab").splitlines():
        parts = line.split("\t")
        if len(parts) >= 3 and parts[2] == tz:
            return parts[0]
    return ""


def read_wifi_config():
    cfg = {"ssid": "", "psk": "", "country": ""}
    for line in read_text(WIFI_CONF).splitlines():
        key, _, val = line.strip().partition("=")
        if key == "country":
            cfg["country"] = val
        elif key == "ssid":
            try:
                cfg["ssid"] = bytes.fromhex(val).decode("utf-8", "replace")
            except ValueError:
                cfg["ssid"] = val.strip('"')
        elif key == "psk":
            cfg["psk"] = val
    return cfg


def wifi_psk(ssid, passphrase):
    """The 256-bit WPA key (what wpa_passphrase computes), so the passphrase itself is not stored."""
    if re.match(r"^[0-9a-fA-F]{64}$", passphrase):
        return passphrase.lower()
    return hashlib.pbkdf2_hmac("sha1", passphrase.encode(), ssid.encode(), 4096, 32).hex()


def render_wifi_config(ssid, psk, country):
    text = ("# Written by the PiNDI web interface.\nctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\n"
            "update_config=0\ncountry=%s\n\nnetwork={\n\tssid=%s\n\tscan_ssid=1\n" % (country, ssid.encode().hex()))
    if psk:
        return text + "\tkey_mgmt=WPA-PSK\n\tpsk=%s\n}\n" % psk
    return text + "\tkey_mgmt=NONE\n}\n"


def boot_config_text():
    """config.txt to edit: its verified copy if there is one (an edit must not build on a damaged file)."""
    return guard_base(CONFIG_TXT)


def write_boot_config(new):
    """Write config.txt (takes effect at the next boot) and make it the verified copy. Call with guard_lock()."""
    write_atomic(CONFIG_TXT, new, None)
    if not guard_save(CONFIG_TXT, new.encode("utf-8")):
        raise GuardError("config.txt was not stored correctly on the memory card (it did not read back as "
                         "written). Try again; if it keeps happening, replace the card.")


def set_wifi_overlay(on):
    """Comment the disable-wifi overlays in config.txt in or out; takes effect at the next boot."""
    with guard_lock():
        text = boot_config_text()
        new = re.sub(r"^#?(dtoverlay=disable-wifi(-pi5)?)$", ("#" if on else "") + r"\1", text, flags=re.M)
        # Also when only its copy lacks the change (an earlier attempt whose copy failed to save). Bytes: the
        # file may not even be text.
        if new != text or new.encode("utf-8") != (read_card(CONFIG_TXT) or b""):
            write_boot_config(new)
    return new != text


def iw_text(s):
    """iw prints the non-ASCII bytes of a network name as \\xNN."""
    return re.sub(rb"\\x([0-9a-fA-F]{2})", lambda m: bytes([int(m.group(1), 16)]), s.encode()).decode(
        "utf-8", "replace")


def wifi_status():
    """{"ssid", "signal", "address"} of the live connection, or None when not connected."""
    if not wifi_present():
        return None
    link = run("iw", "dev", WIFI_IFACE, "link").stdout if shutil.which("iw") else ""
    ssid = re.search(r"^\s*SSID: (.*)$", link, re.M)
    if not ssid:
        return None
    signal = re.search(r"signal: (-?\d+) dBm", link)
    m = re.search(r"inet (\S+)/", run("ip", "-4", "-o", "addr", "show", "dev", WIFI_IFACE).stdout)
    return {"ssid": iw_text(ssid.group(1)), "signal": int(signal.group(1)) if signal else None,
            "address": m.group(1) if m else ""}


def wifi_needs_reboot():
    """Switched on since the last boot, and the hardware is still off."""
    if not wifi_enabled() or wifi_present():
        return False
    try:
        boot = time.time() - float(read_text("/proc/uptime").split()[0])
        return os.lstat(WIFI_WANTS).st_mtime >= boot
    except (OSError, ValueError, IndexError):
        return True


def wifi_state_text():
    if not wifi_enabled():
        return "Off"
    if wifi_needs_reboot():
        return '<span class="warn">Switches on at the next reboot</span>'
    if not wifi_present():
        return '<span class="warn">No Wi-Fi hardware found on this device</span>'
    st = wifi_status()
    if not st:
        return '<span class="warn">Not connected</span>'
    text = "Connected to %s" % esc(st["ssid"])
    if st["signal"] is not None:
        quality = "good" if st["signal"] >= -60 else "fair" if st["signal"] >= -70 else "weak"
        text += " &middot; signal %d dBm (%s)" % (st["signal"], quality)
    return text + " &middot; IP %s" % esc(st["address"] or "waiting for DHCP")


def wifi_scan():
    """Network names nearby, from the last scan (only while the Wi-Fi hardware is on). A scan takes a few
    seconds, so it runs in the background and the page shows the previous one."""
    if wifi_present() and shutil.which("iw") and time.time() - _scan["t"] > 60:
        _scan["t"] = time.time()
        threading.Thread(target=_wifi_scan, daemon=True).start()
    return _scan["ssids"]


def _wifi_scan():
    run("ip", "link", "set", WIFI_IFACE, "up")
    out = run("iw", "dev", WIFI_IFACE, "scan").stdout or run("iw", "dev", WIFI_IFACE, "scan", "dump").stdout
    found = {}
    for block in re.split(r"(?m)^BSS ", out)[1:]:
        ssid = re.search(r"^\s*SSID: (.+)$", block, re.M)
        signal = re.search(r"signal: (-?[\d.]+) dBm", block)
        if ssid and "\\x00" not in ssid.group(1):  # hidden networks
            name, level = iw_text(ssid.group(1)), float(signal.group(1)) if signal else -100
            found[name] = max(level, found.get(name, -100))
    _scan["ssids"] = sorted(found, key=lambda s: -found[s])


def apply_wifi(on):
    if on:
        run("rfkill", "unblock", "wifi")
        run("systemctl", "daemon-reload")
        run("systemctl", "restart", WIFI_UNIT)
        run("networkctl", "reload")
        run("networkctl", "reconfigure", WIFI_IFACE)
    else:
        run("systemctl", "stop", WIFI_UNIT)
        run("ip", "link", "set", WIFI_IFACE, "down")


# ---------------------------------------------------------------- outputs (displays)

def read_kv(path):
    st = {}
    for line in read_text(path).splitlines():
        k, _, v = line.partition("=")
        st[k] = v
    return st


def default_out_stream(n):
    return "OUT_%s" % SERIAL if n == 1 else "OUT_%s_%d" % (SERIAL, n)


def default_in_stream(n):
    return "IN_%s" % SERIAL if n == 1 else "IN_%s_%d" % (SERIAL, n)


def out_setting(env, n, key, default=""):
    """PINDI_OUT<n>_<KEY>, falling back to the original single-output key for output 1."""
    v = env.get("PINDI_OUT%d_%s" % (n, key))
    if v is None and n == 1:
        v = env.get("PINDI_" + key)
    return v if v else default


def via_of(env, n):
    """PINDI_OUT<n>_VIA (PINDI_VIA for all), how streams from other PiNDIs come: auto, ndi or srt."""
    t = out_setting(env, n, "VIA", env.get("PINDI_VIA") or "auto").lower()
    return t if t in ("auto", "ndi", "srt") else "auto"


_ntp = {"t": 0, "ok": False}


def clock_synced():
    if time.time() - _ntp["t"] > 30:
        _ntp["ok"] = run("timedatectl", "show", "-p", "NTPSynchronized", "--value").stdout.strip() == "yes"
        _ntp["t"] = time.time()
    return _ntp["ok"]


def clock_text():
    out = run("timedatectl", "timesync-status").stdout
    server = re.search(r"Server: (\S+)", out)
    offset = re.search(r"Offset: (\S+)", out)
    if clock_synced():
        return "synchronised%s%s" % (" with %s" % esc(server.group(1)) if server else "",
                                    " (offset %s)" % esc(offset.group(1)) if offset else "")
    return ('<span class="warn">not synchronised</span>%s' %
            (" &ndash; trying %s" % esc(server.group(1)) if server else ""))


class NetTraffic:
    """Received/sent bit rate of the wired and Wi-Fi interfaces, sampled in the background."""

    def __init__(self, interval=2.0):
        self.interval = interval
        self.rx = self.tx = None

    @staticmethod
    def _counters():
        rx = tx = 0
        for name in ether_interfaces() + wifi_interfaces():
            base = "/sys/class/net/%s/statistics/" % name
            rx += int(read_text(base + "rx_bytes", "0").strip() or 0)
            tx += int(read_text(base + "tx_bytes", "0").strip() or 0)
        return rx, tx, time.monotonic()

    def _loop(self):
        last = self._counters()
        while True:
            time.sleep(self.interval)
            cur = self._counters()
            dt = cur[2] - last[2]
            if dt > 0:
                self.rx = max(0, cur[0] - last[0]) * 8 / dt
                self.tx = max(0, cur[1] - last[1]) * 8 / dt
            last = cur

    def start(self):
        threading.Thread(target=self._loop, daemon=True).start()

    def link(self):
        """The fastest wired link's speed in Mbit/s, 0 without one."""
        speeds = [int(read_text("/sys/class/net/%s/speed" % n, "0").strip() or 0) for n in ether_interfaces()]
        return max([s for s in speeds if s > 0] or [0])

    def text(self):
        if self.rx is None:
            return "measuring..."
        link = self.link()
        text = "%s in, %s out" % (mbit(self.rx), mbit(self.tx))
        if link:
            text += " (%d Mbit/s link)" % link
            # NDI arrives in bursts well above its average: from about 70 % the audio, which waits behind the
            # video in the same connection, starts to arrive late and cut out (seen on a Pi 3's 100 Mbit/s port).
            if max(self.rx, self.tx) > 0.7 * link * 1e6:
                text += " – close to the link limit: expect audio dropouts and dropped frames (send a smaller stream)"
        elif any(read_text("/sys/class/net/%s/operstate" % n).strip() == "up" for n in wifi_interfaces()):
            text += " (over Wi-Fi)"
        return text


def mbit(bps):
    return "%.1f Mbit/s" % (bps / 1e6) if bps >= 1e5 else "%.0f kbit/s" % (bps / 1e3)


TRAFFIC = NetTraffic()


def h264_encoder():
    """The Pi's hardware H.264 encoder (Pi 3/4) is there."""
    base = "/sys/class/video4linux"
    try:
        return any(read_text(os.path.join(base, d, "name")).strip() == "bcm2835-codec-encode"
                   for d in os.listdir(base))
    except OSError:
        return False


def hx_send_available():
    """Sending NDI|HX needs the NDI Advanced SDK and the Pi's hardware H.264 encoder (Pi 3/4)."""
    return os.path.exists("/usr/local/lib/libndi_advanced.so") and h264_encoder()


CODECS = [("speedhq", "Full NDI (SpeedHQ)"), ("hx", "NDI|HX (H.264, hardware encoder)"),
          ("rtp", "H.264 RTP (hardware encoder, no NDI)"), ("srt", "H.264 SRT (hardware encoder, no NDI)")]
H264_CODECS = ("rtp", "srt")  # sent by this device itself, through the hardware encoder


def srt_available():
    """libsrt is installed (install.sh adds it when it can): SRT streams can be sent and shown."""
    return any(os.path.exists(os.path.join(d, n)) for d in ("/usr/lib/aarch64-linux-gnu", "/usr/lib/arm-linux-gnueabihf",
                                                            "/usr/lib/x86_64-linux-gnu", "/usr/lib")
               for n in ("libsrt-gnutls.so.1.5", "libsrt.so.1.5", "libsrt-openssl.so.1.5", "libsrt-gnutls.so.1.4",
                         "libsrt.so.1.4"))


def srt_url(s, caller_needs_host=True):
    """The parts of "srt://[host]:port[?passphrase=..&latency=..&streamid=..&mode=..]" as a dict (listen: no host,
    "@" or 0.0.0.0, or mode=listener), None if s isn't srt://. ValueError for one the programs can't use. As
    srt_parse() in player/srt_url.c and pindi-sender.c."""
    if not s.lower().startswith("srt://"):
        return None
    if any(c in s for c in "$\"\\`' ") or any(ord(c) < 32 for c in s):
        # Stored in the settings file systemd reads: these (and spaces) are written %-encoded, e.g. %24 for $.
        raise ValueError("Write spaces and the characters $ \" \\ ` ' in an SRT address %-encoded (%20, %24, %22, "
                         "%5C, %60, %27).")
    rest = s[7:] if s[6:7] == "@" else s[6:]
    hostport, _, query = rest.partition("?")
    m = re.match(r"^([A-Za-z0-9.\-]*):(\d{1,5})$", hostport)
    if not m or not 1 <= int(m.group(2)) <= 65535:
        raise ValueError("An SRT address is srt://<host>:<port> to call a sender (or receiver), or srt://:<port> "
                         "to listen.")
    u = {"host": m.group(1), "port": int(m.group(2)), "passphrase": "", "latency": None, "streamid": ""}
    u["listen"] = u["host"] in ("", "0.0.0.0")
    for part in filter(None, query.split("&")):
        key, eq, val = part.partition("=")
        if not eq:
            continue
        val = urllib.parse.unquote(val)
        key = key.lower()
        if key == "passphrase":
            if not 10 <= len(val) <= 79:
                raise ValueError("The SRT passphrase must be 10 to 79 characters.")
            u["passphrase"] = val
        elif key == "latency":
            if not (val.isdigit() and 20 <= int(val) <= 8000):
                raise ValueError("The SRT latency must be 20 to 8000 ms.")
            u["latency"] = int(val)
        elif key == "streamid":
            u["streamid"] = val[:127]
        elif key == "mode":
            if val.lower() not in ("listener", "caller"):
                raise ValueError("The SRT mode must be listener or caller.")
            u["listen"] = val.lower() == "listener"
    if not u["listen"] and not u["host"]:
        raise ValueError("To call, an SRT address needs the host: srt://<host>:<port>.")
    return u


def srt_shown(s):
    """An SRT address without its passphrase (status, API, logs). As stream_shown() in player/status.c."""
    if not s.lower().startswith("srt://") or "?" not in s:
        return s
    base, _, query = s.partition("?")
    parts = [p for p in query.split("&") if p]
    keep = [p for p in parts if not p.lower().startswith("passphrase=")]
    return base + ("?" + "&".join(keep) if keep else "") + (" (encrypted)" if len(keep) < len(parts) else "")


def rtp_url(s):
    """(group, port) of an output stream "rtp://[group]:port" ("" for no group: sent to this device), None if
    the stream isn't RTP. ValueError for an rtp:// stream the player can't use. As rtp_url() in player/rtp_net.c."""
    if not s.lower().startswith("rtp://"):
        return None
    m = re.match(r"^@?([0-9.]*):(\d{1,5})$", s[6:])
    if not m:
        raise ValueError("An RTP stream is rtp://<multicast group>:<port>, or rtp://:<port> for a stream sent to "
                         "this device.")
    host, port = m.group(1), int(m.group(2))
    if host:
        try:
            host = str(ipaddress.IPv4Address(host))
        except ValueError:
            raise ValueError("%s is not an IPv4 address." % host)
    if not 1024 <= port <= 65532:
        raise ValueError("The RTP port must be between 1024 and 65532 (the next three carry RTCP and audio).")
    return (host if host and ipaddress.IPv4Address(host).is_multicast else ""), port


def check_stream(s, backup=False):
    """An error message for an output's stream (NDI name, rtp:// or srt:// address), or None. The backup
    stream is NDI only: the player switches to it while searching for an NDI stream."""
    if not valid_name(s) or len(s) > 159:  # the player keeps 159 characters
        return "Invalid stream name." if len(s) <= 159 else "The stream is too long (at most 159 characters)."
    try:
        if (rtp_url(s) or srt_url(s)) and backup:
            return "The backup stream must be an NDI stream."
    except ValueError as e:
        return str(e)
    return None


def own_ports(s):
    """The UDP ports of this device an RTP or SRT stream receives on (RTP: the port, RTCP and audio), else
    an empty set: an NDI stream, a multicast group (each group has its own socket) or an SRT call."""
    try:
        r = rtp_url(s)
        if r and not r[0]:
            return set(range(r[1], r[1] + 4))
        u = srt_url(s)
        if u and u["listen"]:
            return {u["port"]}
    except ValueError:
        pass
    return set()


def port_clash(env, n, stream, source_ip):
    """An error if output n's stream would receive on a port another enabled output or SRT input already
    has: Linux gives a port's RTP to one socket only, and one SRT listener has a port. Outputs with the
    same stream and source IP share one receiver, so they may."""
    mine = own_ports(stream)
    if not mine:
        return None
    if mine & OFFER_PORTS:
        return "Ports 9101-9108 carry this device's streams to other PiNDIs: use another port."
    for m in range(1, 9):
        if m == n or out_setting(env, m, "ENABLED") == "0" or not out_setting(env, m, "STREAM"):
            continue
        other, ip = out_setting(env, m, "STREAM"), out_setting(env, m, "SOURCE_IP")
        if mine & own_ports(other) and (other != stream or ip != source_ip):
            return ("Output %d already receives on this port (%s): use another port, or the same stream and "
                    "source IP to share it." % (m, srt_shown(other)))
    for slot, s in configured_inputs(env).items():
        if s.get("ENABLED") == "1" and s.get("CODEC") == "srt" and mine & own_ports(s.get("SRT_URL", "")):
            return "Input %d already sends SRT on this port: use another port." % slot
    return None


def rtp_dest(s):
    """A sender's RTP destination "ip:port" (unicast or multicast), normalized; ValueError if invalid."""
    m = re.match(r"^\s*([0-9.]+):(\d{1,5})\s*$", s)
    if not m:
        raise ValueError("The RTP destination is an IPv4 address and port, e.g. 239.255.0.1:5004.")
    try:
        ip = ipaddress.IPv4Address(m.group(1))
    except ValueError:
        raise ValueError("%s is not an IPv4 address." % m.group(1))
    port = int(m.group(2))
    if not 1024 <= port <= 65532:
        raise ValueError("The RTP port must be between 1024 and 65532 (the next three carry RTCP and audio).")
    if ip.is_unspecified or ip.is_loopback or str(ip) == "255.255.255.255":
        raise ValueError("%s can't receive a stream." % ip)
    return "%s:%d" % (ip, port)
AUDIO_SYNCS = [("on", "In step with this Pi's clock (recommended)"), ("off", "As the device delivers it")]
RANGES = [("full", "Normal (most capture cards and webcams)"), ("video", "Already video range (16-235)")]
# Flicker from LED lights. USB cameras' own settings (capture cards have none: set the camera itself).
ANTIFLICKERS = [("", "The camera's own setting"), ("60", "60 Hz (North America)"), ("50", "50 Hz (Europe, most of "
                "the world)"), ("auto", "Automatic"), ("off", "Off")]
SHUTTERS = [("", "The camera's own setting"), ("auto", "Automatic"), ("60", "1/60 s (60 Hz power)"),
            ("120", "1/120 s (60 Hz power, bright rooms)"), ("30", "1/30 s (60 Hz power, LEDs at 60 Hz)"),
            ("50", "1/50 s (50 Hz power)"), ("100", "1/100 s (50 Hz power, bright rooms)"),
            ("25", "1/25 s (50 Hz power, LEDs at 50 Hz)")]
DEFLICKERS = [("off", "Off"), ("fast", "Fast flicker (quick shimmer)"), ("slow", "Slow strobe (pulsing)"),
              ("veryslow", "Very slow strobe (a pulse every few seconds)")]
DEFLICKER_STRENGTHS = [("normal", "Normal"), ("strong", "Strong (deep flicker, e.g. Christmas lights)"),
                       ("max", "Maximum")]


def ndi_info():
    """What the player found out about the installed NDI SDK (/run/pindi/ndi)."""
    info = read_kv(RUN_DIR + "/ndi")
    version = info.get("version", "").split()  # "NDI SDK LINUX 13:10:53 Apr 13 2026 6.3.2.0"
    return {"version": version[-1] if version else "", "hx_receive": info.get("hx_receive") == "1"}


def version():
    return read_text(VERSION_FILE).strip() or "unknown"


# ---------------------------------------------------------------- health

_THROTTLE = [(0, "under-voltage"), (1, "CPU frequency capped"), (2, "throttled"), (3, "soft temperature limit")]
_throttle_cache = {"t": 0, "v": 0}


def throttled():
    """vcgencmd get_throttled bits (Pi firmware). Cached: it is a subprocess."""
    if time.time() - _throttle_cache["t"] > 10:
        m = re.search(r"0x([0-9a-fA-F]+)", run("vcgencmd", "get_throttled").stdout if os.path.exists(
            "/usr/bin/vcgencmd") else "")
        _throttle_cache["v"] = int(m.group(1), 16) if m else 0
        _throttle_cache["t"] = time.time()
    return _throttle_cache["v"]


def metrics():
    """The numbers behind health() and the network traffic, for the API (the endpoint manager graphs them).
    None where unknown."""
    temp = read_text("/sys/class/thermal/thermal_zone0/temp").strip()
    mem = {}
    for line in read_text("/proc/meminfo").splitlines():
        k, _, v = line.partition(":")
        mem[k] = int(v.split()[0]) if v.split() else 0
    st = os.statvfs("/")
    return {"cpu_temp": round(int(temp) / 1000, 1) if temp.isdigit() else None,
            "load": round(os.getloadavg()[0], 2), "cores": os.cpu_count() or 1,
            "memory_pct": round(100 - 100.0 * mem.get("MemAvailable", 0) / mem["MemTotal"], 1)
            if mem.get("MemTotal") else None,
            "storage_pct": round(100 - 100.0 * st.f_bavail / st.f_blocks, 1),
            "uptime": int(float((read_text("/proc/uptime").split() or ["0"])[0])), "throttled": throttled(),
            "rx_bps": None if TRAFFIC.rx is None else int(TRAFFIC.rx),
            "tx_bps": None if TRAFFIC.tx is None else int(TRAFFIC.tx), "link_mbps": TRAFFIC.link()}


def health():
    """(summary, power/thermal warning) for the Device card."""
    m = metrics()
    parts = []
    if m["cpu_temp"] is not None:
        parts.append("CPU %.0f °C" % m["cpu_temp"])
    parts.append("load %.1f (%d cores)" % (m["load"], m["cores"]))
    if m["memory_pct"] is not None:
        parts.append("memory %.0f%% used" % m["memory_pct"])
    parts.append("storage %.0f%% used" % m["storage_pct"])
    parts.append("up %s" % duration(m["uptime"]))
    t = m["throttled"]
    now = [name for bit, name in _THROTTLE if t & (1 << bit)]
    past = [name for bit, name in _THROTTLE if t & (1 << (bit + 16)) and not t & (1 << bit)]
    warn = ""
    if now:
        warn = "Now: %s." % ", ".join(now)
    if past:
        warn += (" " if warn else "") + "Since boot: %s." % ", ".join(past)
    if t & 0x10001:
        warn += " Use a proper 5 V power supply (Pi 3: 2.5 A, Pi 4: 3 A, Pi 5: 5 A) and a short cable."
    elif t & 0xE000E:
        warn += " Improve cooling (heatsink/fan, ventilated case)."
    return " · ".join(parts), warn.strip() or "OK"


def duration(sec):
    sec = int(sec)
    d, h, m = sec // 86400, sec // 3600 % 24, sec // 60 % 60
    return ("%d d %d h" % (d, h)) if d else ("%d h %d min" % (h, m)) if h else "%d min" % m


# ---------------------------------------------------------------- device name, NDI network settings

def write_ndi_config(cfg):
    """The NDI config holds the vendor licence ID: readable by the media services' user, not by everyone."""
    os.makedirs(os.path.dirname(NDI_CONFIG), exist_ok=True)
    write_atomic(NDI_CONFIG, json.dumps(cfg, indent=2) + "\n", 0o640, MEDIA_GROUP)


def read_ndi_config():
    try:
        cfg = json.loads(read_text(NDI_CONFIG) or "{}")
        return cfg if isinstance(cfg, dict) else {}
    except ValueError:
        return {}


TRANSPORTS = [("tcp", "TCP (recommended)"), ("udp", "UDP (the NDI default)")]


def ndi_transport(ndi):
    """How this device receives NDI: "tcp" when reliable UDP is switched off in favour of TCP."""
    rudp_off = ndi.get("rudp", {}).get("recv", {}).get("enable") is False
    return "tcp" if rudp_off and ndi.get("tcp", {}).get("recv", {}).get("enable") else "udp"


def set_ndi_transport(ndi, transport):
    # NDI's reliable UDP stalls every receiver for a second or more when packets are lost, then resets
    # the connection; TCP rides it out. Both choices are written out, so install.sh can tell a device
    # that never chose (and gets TCP) from one that chose UDP.
    on = transport == "tcp"
    ndi["rudp"] = {"recv": {"enable": not on}}
    ndi["unicast"] = {"recv": {"enable": not on}}
    ndi["tcp"] = {"recv": {"enable": on}}


def ndi_settings():
    ndi = read_ndi_config().get("ndi", {})
    nets, groups, vendor = ndi.get("networks", {}), ndi.get("groups", {}), ndi.get("vendor", {})
    return {"discovery": nets.get("discovery", "") or "", "send_groups": groups.get("send", "") or "",
            "recv_groups": groups.get("recv", "") or "", "machinename": ndi.get("machinename", "") or "",
            "transport": ndi_transport(ndi), "vendor_name": vendor.get("name", "") or "",
            "vendor_id": vendor.get("id", "") or ""}


def ndi_advanced():
    """The NDI Advanced SDK is installed (needed to send NDI|HX)."""
    return os.path.exists("/usr/local/lib/libndi_advanced.so")


def ndi_evaluation():
    """The Advanced SDK runs as its evaluation build: no vendor licence in the NDI config. It then stops a
    stream's NDI|HX video after 30 minutes (sound and Full NDI go on)."""
    return ndi_advanced() and not ndi_settings()["vendor_id"]


def write_ndi_settings(discovery, send_groups, recv_groups, machinename, transport, vendor_name="", vendor_id=""):
    """Update our keys in ndi-config.v1.json, keeping anything else that is in there."""
    cfg = read_ndi_config()
    ndi = cfg.setdefault("ndi", {})
    set_ndi_transport(ndi, transport)
    if vendor_id:  # an NDI Advanced SDK licence (from licensing@ndi.video)
        ndi["vendor"] = {"name": vendor_name, "id": vendor_id}
    else:
        ndi.pop("vendor", None)
    for section, key, val in (("networks", "discovery", discovery), ("groups", "send", send_groups),
                              ("groups", "recv", recv_groups)):
        sec = ndi.setdefault(section, {})
        if val:
            sec[key] = val
        else:
            sec.pop(key, None)
        if not sec:
            ndi.pop(section)
    if machinename:
        ndi["machinename"] = machinename
    else:
        ndi.pop("machinename", None)
    if not ndi:
        cfg.pop("ndi")
    write_ndi_config(cfg)


_tz_cache = []


def timezones():
    if not _tz_cache:
        _tz_cache.extend(run("timedatectl", "list-timezones").stdout.split() or ["UTC"])
    return _tz_cache


def current_timezone():
    return run("timedatectl", "show", "-p", "Timezone", "--value").stdout.strip() or "UTC"


REBOOT_TIMER = "/etc/systemd/system/pindi-reboot.timer"
REBOOT_SERVICE = "/etc/systemd/system/pindi-reboot.service"


def reboot_time():
    """"HH:MM" of the scheduled daily reboot, or ""."""
    m = re.search(r"^OnCalendar=\*-\*-\* (\d\d:\d\d):00$", read_text(REBOOT_TIMER), re.M)
    return m.group(1) if m else ""


def set_reboot_time(hhmm):
    if hhmm == reboot_time():
        return
    if not hhmm:
        run("systemctl", "disable", "--now", "pindi-reboot.timer")
        for f in (REBOOT_TIMER, REBOOT_SERVICE):
            try:
                os.remove(f)
            except OSError:
                pass
        run("systemctl", "daemon-reload")
        log("daily reboot: off")
        return
    write_atomic(REBOOT_SERVICE, "[Unit]\nDescription=PiNDI scheduled daily reboot\n\n[Service]\nType=oneshot\n"
                                 "ExecStart=/usr/bin/systemctl reboot\n")
    write_atomic(REBOOT_TIMER, "[Unit]\nDescription=PiNDI scheduled daily reboot\n\n[Timer]\n"
                               "OnCalendar=*-*-* %s:00\n\n[Install]\nWantedBy=timers.target\n" % hhmm)
    run("systemctl", "daemon-reload")
    run("systemctl", "enable", "--now", "pindi-reboot.timer")
    log("daily reboot: %s" % hhmm)


OS_UPDATE_UNIT = "pindi-os-update"  # the .service is installed by install.sh
OS_UPDATE_TIMER = "/etc/systemd/system/pindi-os-update.timer"
OS_UPDATE_LOG = "/var/log/pindi-os-update.log"


def os_update_time():
    """"HH:MM" of the daily operating-system update, or "" (off, the default: apt never runs on its own)."""
    m = re.search(r"^OnCalendar=\*-\*-\* (\d\d:\d\d):00$", read_text(OS_UPDATE_TIMER), re.M)
    return m.group(1) if m else ""


def set_os_update_time(hhmm):
    if hhmm == os_update_time():
        return
    if not hhmm:
        run("systemctl", "disable", "--now", OS_UPDATE_UNIT + ".timer")
        try:
            os.remove(OS_UPDATE_TIMER)
        except OSError:
            pass
        run("systemctl", "daemon-reload")
        log("os updates: off")
        return
    # Not Persistent: a run missed while switched off must not start in the middle of a show at power-on.
    write_atomic(OS_UPDATE_TIMER, "[Unit]\nDescription=PiNDI daily operating-system updates\n\n[Timer]\n"
                                  "OnCalendar=*-*-* %s:00\n\n[Install]\nWantedBy=timers.target\n" % hhmm)
    run("systemctl", "daemon-reload")
    run("systemctl", "enable", "--now", OS_UPDATE_UNIT + ".timer")
    log("os updates: daily at %s" % hhmm)


def os_update_text():
    """Last operating-system update, for the Device card."""
    if run("systemctl", "is-active", OS_UPDATE_UNIT + ".service").stdout.strip() in ("activating", "active"):
        return "installing now"
    try:
        when = time.strftime("%Y-%m-%d %H:%M", time.localtime(os.path.getmtime(OS_UPDATE_LOG)))
        text = read_text(OS_UPDATE_LOG)
        state = "OK" if "PINDI-OS-UPDATE-OK" in text else '<span class="warn">failed (see the log)</span>'
        out = "last run %s, %s" % (when, state)
    except OSError:
        out = "never installed from this device"
    out += " &middot; daily at %s" % os_update_time() if os_update_time() else " &middot; automatic: off"
    if os.path.exists("/run/reboot-required"):
        out += ' &middot; <span class="warn">reboot needed to finish</span>'
    if os_update_overdue():
        days = int((time.time() - last_package_update()) // 86400)
        out += ('<span class="hint block warn">No operating-system updates for %d days: security fixes are '
                'missing. Press <b>Install OS updates now</b> (System) or set a daily time (Device settings).'
                '</span>' % days)
    return out


def act_os_update_now():
    if run("systemctl", "is-active", OS_UPDATE_UNIT + ".service").stdout.strip() in ("activating", "active"):
        return ("err", "Operating-system updates are already being installed.")
    r = run("systemctl", "start", "--no-block", OS_UPDATE_UNIT + ".service")
    if r.returncode:
        return ("err", "Could not start the update: %s" % (r.stderr.strip() or "run install.sh again"))
    log("os updates: started by hand")
    return ("ok", "Installing operating-system updates in the background (needs internet; a few minutes). "
                  "Video keeps running; see the OS update log.")


def device_name():
    return ndi_settings()["machinename"] or socket.gethostname()


def ndi_host_name():
    """How NDI shows this device in source names: "NAME (stream)"."""
    return ndi_settings()["machinename"] or socket.gethostname().upper()


_HOSTNAME = re.compile(r"^[A-Za-z0-9]([A-Za-z0-9-]{0,61}[A-Za-z0-9])?$")


def set_hostname(name):
    old = socket.gethostname()
    if name == old:
        return False
    r = run("hostnamectl", "set-hostname", name)
    if r.returncode:
        raise RuntimeError(r.stderr.strip() or "hostnamectl failed")
    lines = [l for l in read_text("/etc/hosts").splitlines() if not l.startswith("127.0.1.1")]
    lines.append("127.0.1.1\t%s" % name)
    write_atomic("/etc/hosts", "\n".join(lines) + "\n")
    return True


def shown_text(n):
    """Frames per second that actually reached the screen (5 s average, from out<n>.latency)."""
    fps = read_kv("%s/out%d.latency" % (RUN_DIR, n)).get("fps")
    return "%.2f fps on screen" % float(fps) if fps else ""


def latency_text(n):
    """Human summary of /run/pindi/out<n>.latency (5 s averages of frames that reached the screen)."""
    lat = read_kv("%s/out%d.latency" % (RUN_DIR, n))
    if "pi_avg" not in lat:
        return ""
    pi = "%.0f ms on this Pi" % float(lat["pi_avg"])
    if "total_avg" not in lat:
        return pi + " (sender gives no timestamp)"
    total = float(lat["total_avg"])
    if not -10000 < total < 10000:
        return pi + " (sender and Pi clocks disagree)"
    if total < float(lat["pi_avg"]):
        # Impossible unless the sender's clock runs ahead of this Pi's.
        return pi + (" – sender → screen not measurable: the sender's clock is at least %.0f ms ahead "
                     "of this Pi's. Sync the sender's clock (Windows: w32tm /resync)." %
                     (float(lat["pi_avg"]) - total))
    text = "%.0f ms sender → screen (%.0f–%.0f), of which %s" % (
        total, float(lat["total_min"]), float(lat["total_max"]), pi)
    if not clock_synced():
        text += " – Pi clock not NTP-synced, sender figure approximate"
    return text


_player = {"t": 0, "ok": False}


def player_running():
    """systemctl is-active pindi, cached for 2 s (the status poll asks for it every 3 s per browser)."""
    if time.time() - _player["t"] > 2:
        _player["ok"] = run("systemctl", "is-active", "pindi.service").stdout.strip() == "active"
        _player["t"] = time.time()
    return _player["ok"]


def outputs():
    """Display outputs as detected by the player, with their settings and live status."""
    env = read_env()
    running = player_running()
    hx = ndi_info()["hx_receive"]
    out = []
    for line in read_text(RUN_DIR + "/outputs").splitlines():
        parts = line.split("\t")
        if len(parts) < 3 or not parts[0].isdigit():
            continue
        n = int(parts[0])
        st = read_kv("%s/out%d.status" % (RUN_DIR, n))
        if not running:
            st["state"] = "player not running"
        modes = [m for m in read_text("%s/out%d.modes" % (RUN_DIR, n)).split() if re.match(r"^\d+x\d+@\d+\*?$", m)]
        bandwidth = out_setting(env, n, "BANDWIDTH", env.get("PINDI_BANDWIDTH") or "highest").lower()
        fmt = ""
        if running and st.get("state", "").startswith("playing"):
            # Without the HX decoder the SDK can only have negotiated SpeedHQ with the sender. With it,
            # the player checks the codec once per stream (out<n>.codec).
            codec = read_kv("%s/out%d.codec" % (RUN_DIR, n))
            src = st.get("source", "").lower()
            if src.endswith("(h.264 over srt)"):  # a PiNDI sender's offer, taken instead of its NDI stream
                fmt = "H.264 over SRT (from a PiNDI sender)"
            elif src.startswith("rtp://") or src.startswith("srt://"):
                kind = "H.264 RTP" if src.startswith("rtp://") else "H.264 SRT"
                fmt = codec.get("codec", kind) if codec.get("source") == st.get("source") else kind
            elif not hx:
                fmt = "Full NDI (SpeedHQ)"
            elif codec.get("source") == st.get("source") and codec.get("codec"):
                fmt = codec["codec"]
            else:
                fmt = "Full NDI or NDI|HX (checking...)"
            if bandwidth == "lowest" and "over SRT" not in fmt:
                fmt += ", low-bandwidth preview"
        out.append({
            "n": n, "connector": parts[1], "link": parts[2], "mode": parts[3] if len(parts) > 3 else "",
            "enabled": out_setting(env, n, "ENABLED", "1") != "0",
            "stream": out_setting(env, n, "STREAM"), "source_ip": out_setting(env, n, "SOURCE_IP"),
            "backup": out_setting(env, n, "BACKUP_STREAM"),
            "overlay": out_setting(env, n, "OVERLAY"), "overlay_ip": out_setting(env, n, "OVERLAY_SOURCE_IP"),
            "overlay_state": overlay_text(n) if running and out_setting(env, n, "OVERLAY") else "",
            "standby": out_setting(env, n, "STANDBY_MIN", "0"),
            "cec": out_setting(env, n, "CEC", "0") == "1",
            "cec_remote": out_setting(env, n, "CEC_REMOTE", "0") == "1",
            "rotate": out_setting(env, n, "ROTATE", "0"), "mirror": out_setting(env, n, "MIRROR", "none"),
            "brightness": out_setting(env, n, "BRIGHTNESS", "0"),
            "pacing": out_setting(env, n, "PACING", "fast"),
            "via": via_of(env, n),
            "low_delay": out_setting(env, n, "LOW_DELAY", "0") == "1",
            "bandwidth": "lowest" if bandwidth == "lowest" else "highest", "format": fmt,
            "mode_setting": out_setting(env, n, "MODE"),
            "audio_out": out_setting(env, n, "AUDIO", "hdmi").lower(),
            "audio_delay": out_setting(env, n, "AUDIO_DELAY_MS", "80"),
            "audio": read_text("%s/out%d.audio" % (RUN_DIR, n)).strip()
            if running and st.get("state", "").startswith("playing") else "",
            "modes": [m.rstrip("*") for m in modes],
            "preferred_mode": next((m.rstrip("*") for m in modes if m.endswith("*")), ""),
            "state": st.get("state", "-"), "target": st.get("target", default_out_stream(n)),
            "source": st.get("source", ""), "video": st.get("video", ""),
            "latency": latency_text(n) if running and st.get("state", "").startswith("playing") else "",
            "shown": shown_text(n) if running and st.get("state", "").startswith("playing") else "",
        })
    return out


# ---------------------------------------------------------------- inputs (capture devices)

def _stable_path(dev, by_port=False):
    """/dev/v4l/by-id (or by-path) link for /dev/videoN, so the setting survives re-plugging.
    by_port: by-path only. Identical cards without a serial number share one by-id link, which
    then points at either of them; the USB port tells them apart."""
    for d in ("/dev/v4l/by-path",) if by_port else ("/dev/v4l/by-id", "/dev/v4l/by-path"):
        try:
            for name in sorted(os.listdir(d)):
                p = os.path.join(d, name)
                if os.path.realpath(p) == dev:
                    return p
        except OSError:
            pass
    return dev


def capture_modes(dev):
    """[(value, label)] of capture modes, e.g. ("MJPG 1920x1080@30", "MJPEG 1920x1080 @ 30 fps")."""
    modes, fourcc, size = [], None, None
    try:
        listing = subprocess.run(("v4l2-ctl", "-d", dev, "--list-formats-ext"), capture_output=True, text=True,
                                 timeout=5).stdout
    except subprocess.TimeoutExpired:
        listing = ""  # a hung device (e.g. dropping off USB) must not hang the page
    for line in listing.splitlines():
        m = re.match(r"\s*\[\d+\]: '(\w+)'", line)
        if m:
            fourcc, size = m.group(1), None
            continue
        m = re.match(r"\s*Size: Discrete (\d+)x(\d+)", line)
        if m:
            size = (int(m.group(1)), int(m.group(2)))
            continue
        m = re.search(r"\(([\d.]+) fps\)", line)
        if m and size and fourcc in ("MJPG", "YUYV", "UYVY"):
            fps = float(m.group(1))
            modes.append((fourcc, size[0], size[1], fps))
    modes.sort(key=lambda x: (x[0] != "MJPG", -x[1] * x[2], -x[3]))
    names = {"MJPG": "MJPEG", "YUYV": "YUYV (raw)", "UYVY": "UYVY (raw)"}
    return [("%s %dx%d@%g" % m, "%s %dx%d @ %g fps" % (names[m[0]], m[1], m[2], m[3])) for m in modes]


CSI_RECEIVERS = ("rp1-cfe-csi2_ch0", "unicam-image")  # a camera connector's video node (Pi 5, Pi 3/4)


def _read_bytes(path):
    try:
        with open(path, "rb") as f:
            return f.read()
    except OSError:
        return b""


def csi_bridge(sysdir):
    """The TC358743 (its I2C name) wired to the camera connector of this receiver video node, "" if none
    answered at boot: the bridge's device-tree endpoint points at the receiver's."""
    node = os.path.join(sysdir, "device", "of_node")
    mine = {_read_bytes(os.path.join(node, p, "endpoint", "phandle")) for p in ("port", "port@0")} - {b""}
    base = "/sys/bus/i2c/drivers/tc358743"
    try:
        names = os.listdir(base)
    except OSError:
        return ""
    for name in names:
        if _read_bytes(os.path.join(base, name, "of_node", "port", "endpoint", "remote-endpoint")) in mine:
            return name
    return ""


def csi_connector(sysdir):
    """CAM0 or CAM1, from the receiver's address (Pi 5: RP1 CSI-2 0 at 1f00110000; Pi 3/4: CSI-2 0 at
    3f800000 / fe800000, which only Compute Modules wire to a connector)."""
    dev = os.path.basename(os.path.realpath(os.path.join(sysdir, "device")))
    return "CAM0" if dev.startswith(("1f00110000.", "3f800000.", "fe800000.")) else "CAM1"


CSI_BEGIN, CSI_END = "# --- PiNDI CSI-2 begin ---", "# --- PiNDI CSI-2 end ---"
CSI_LANES = [("", "Nothing, or a camera"), ("2", "TC358743 HDMI bridge, 2 lanes (up to 1080p30)"),
             ("4", "TC358743 HDMI bridge, 4 lanes (up to 1080p60)")]


def camera_connectors():
    """[(key, label, lane choices)]: this model's camera connectors that can take an HDMI bridge."""
    model = read_text("/proc/device-tree/model").strip("\x00\n ")
    if re.match(r"Raspberry Pi (400|500)", model):
        return []
    if re.match(r"Raspberry Pi 5 ", model) or "Compute Module 5" in model:
        return [("CAM0", "CAM/DISP 0", ("2", "4")), ("CAM1", "CAM/DISP 1", ("2", "4"))]
    if "Compute Module" in model:
        return [("CAM0", "CAM0", ("2",)), ("CAM1", "CAM1", ("2", "4"))]
    if re.match(r"Raspberry Pi [34] ", model):
        return [("CAM1", "Camera connector", ("2",))]
    return []


def csi_overlays(env):
    """config.txt lines for the HDMI bridges set up in env (PINDI_CSI_CAM0/1 = lanes), and the I2S sound card for
    the one whose audio is wired to the Pi (PINDI_CSI_AUDIO). install.sh writes the same lines when it rebuilds
    PiNDI's block."""
    out = []
    for cam in ("CAM0", "CAM1"):
        lanes = env.get("PINDI_CSI_" + cam, "")
        if lanes in ("2", "4"):
            out.append("dtoverlay=tc358743" + (",cam0" if cam == "CAM0" else "") + (",4lane" if lanes == "4" else ""))
    if csi_audio(env):
        out.append("dtoverlay=tc358743-audio")
    return out


def csi_audio(env):
    """The connector whose HDMI bridge's sound reaches the Pi over I2S (GPIO 18-20), "" if none. One at most: the
    header has one set of I2S pins, and the bridge drives their clock."""
    cam = env.get("PINDI_CSI_AUDIO", "")
    return cam if cam in ("CAM0", "CAM1") and env.get("PINDI_CSI_" + cam, "") in ("2", "4") else ""


def csi_audio_status(want):
    """What the I2S sound card does now compared with the setting: (text, restart needed)."""
    have = os.path.exists("/proc/asound/tc358743")
    if want and have:
        return ("I2S sound card ready: the bridge's input below has an Audio setting.", False)
    if want:
        return ("Restart the device to apply this.", True)
    return ("The I2S sound card stays until the device restarts.", True) if have else ("", False)


def set_csi_overlays(env):
    """Write them into PiNDI's block of config.txt (under [all]); True if that changed it. They take effect at the
    next boot."""
    with guard_lock():
        text = boot_config_text()
        block = "\n".join([CSI_BEGIN] + csi_overlays(env) + [CSI_END]) + "\n"
        old = re.compile(r"^%s\n.*?^%s\n" % (re.escape(CSI_BEGIN), re.escape(CSI_END)), re.M | re.S)
        end = re.compile(r"^# --- PiNDI end ---$", re.M)
        if old.search(text):
            new = old.sub(lambda m: block, text, count=1)
        elif end.search(text):
            new = end.sub(lambda m: block + m.group(0), text, count=1)
        else:
            new = text.rstrip("\n") + "\n[all]\n" + block
        # Also when only its copy lacks the change (an earlier attempt whose copy failed to save). Bytes: the
        # file may not even be text.
        if new != text or new.encode("utf-8") != (read_card(CONFIG_TXT) or b""):
            write_boot_config(new)
    return new != text


def csi_running():
    """{connector: lanes of the HDMI bridge found there (0: none answered)} for the receivers running now."""
    out = {}
    base = "/sys/class/video4linux"
    try:
        names = os.listdir(base)
    except OSError:
        names = []
    for name in names:
        sysdir = os.path.join(base, name)
        if read_text(os.path.join(sysdir, "name")).strip() in CSI_RECEIVERS:
            bridge = csi_bridge(sysdir)
            lanes = _read_bytes("/sys/bus/i2c/drivers/tc358743/%s/of_node/port/endpoint/data-lanes" % bridge)
            out[csi_connector(sysdir)] = len(lanes) // 4 if bridge else 0
    return out


def csi_status(key, want):
    """What the connector does now compared with its setting: (text, restart needed)."""
    have = csi_running().get(key)
    try:
        since_boot = os.path.getmtime(CONFIG_TXT) > time.time() - float(read_text("/proc/uptime").split()[0])
    except (OSError, ValueError, IndexError):
        since_boot = False
    if not want:
        return ("", bool(have)) if not have else ("An HDMI bridge is still active until the device restarts.", True)
    if have == int(want):
        return ("HDMI bridge found: it is listed below as an input.", False)
    if since_boot or (have and have != int(want)):
        return ("Restart the device to apply this.", True)
    return ("No HDMI bridge answered here: check the ribbon cable (contacts facing the right way) and that the "
            "board is a TC358743.", False)


def detected_inputs():
    """USB video capture devices currently plugged in, and HDMI bridges on the camera connectors."""
    found = []
    base = "/sys/class/video4linux"
    try:
        names = sorted(os.listdir(base), key=lambda s: int(re.sub(r"\D", "", s) or 0))
    except OSError:
        names = []
    for name in names:
        sysdir = os.path.join(base, name)
        if read_text(os.path.join(sysdir, "name")).strip() in CSI_RECEIVERS:
            if csi_bridge(sysdir):
                dev = "/dev/" + name
                cam = csi_connector(sysdir)
                found.append({"dev": dev, "label": "HDMI bridge (TC358743) on %s" % cam, "modes": [], "csi": cam,
                              "id": _stable_path(dev, by_port=True)})
            continue
        driver = os.path.basename(os.path.realpath(os.path.join(sysdir, "device", "driver")))
        if driver != "uvcvideo" or read_text(os.path.join(sysdir, "index")).strip() not in ("", "0"):
            continue  # not a USB capture device, or its metadata node
        dev = "/dev/" + name
        modes = capture_modes(dev)
        if not modes:
            continue
        label = read_text(os.path.join(sysdir, "name")).strip()
        a, sep, b = label.partition(": ")
        if sep and a.strip() == b.strip():
            label = a.strip()  # UVC names are often "NAME: NAME"
        usb = os.path.realpath(os.path.join(sysdir, "device", ".."))
        found.append({"dev": dev, "label": label, "modes": modes, "csi": "",
                      "model": read_text(os.path.join(usb, "idVendor")).strip() + ":" +
                               read_text(os.path.join(usb, "idProduct")).strip()})
    models = [d["model"] for d in found if "model" in d]
    for d in found:
        if "model" in d:
            d["id"] = _stable_path(d["dev"], by_port=models.count(d.pop("model")) > 1)
    return found


def configured_inputs(env):
    """{slot: settings} from PINDI_IN<n>_* keys."""
    slots = {}
    for key, val in env.items():
        m = re.match(r"^PINDI_IN(\d+)_(DEVICE|ENABLED|NAME|MODE|AUDIO|AUDIO_SYNC|CODEC|RANGE|RTP_DEST|SRT_URL|KBPS|"
                     r"ANTIFLICKER|SHUTTER|DEFLICKER|DEFLICKER_STRENGTH|RECORD|OFFER_SRT)$", key)
        if m:
            slots.setdefault(int(m.group(1)), {})[m.group(2)] = val
    return {n: s for n, s in slots.items() if s.get("DEVICE")}


def inputs():
    """Detected devices merged with configured ones (configured but unplugged ones are listed too)."""
    env = read_env()
    conf = configured_inputs(env)
    by_dev = {s["DEVICE"]: n for n, s in conf.items()}
    out = []
    for d in detected_inputs():
        slot = by_dev.pop(d["id"], None)
        s = conf.get(slot, {})
        out.append(dict(d, slot=slot, present=True, enabled=s.get("ENABLED") == "1",
                        name=s.get("NAME", ""), mode=s.get("MODE", ""), audio_setting=s.get("AUDIO", "auto"),
                        audio_sync=s.get("AUDIO_SYNC", "on"), codec=s.get("CODEC", "speedhq"),
                        range=s.get("RANGE", "full"), rtp_dest=s.get("RTP_DEST", ""),
                        srt_url=s.get("SRT_URL", ""), kbps=s.get("KBPS", ""),
                        antiflicker=s.get("ANTIFLICKER", ""), shutter=s.get("SHUTTER", ""),
                        deflicker=s.get("DEFLICKER", "off"),
                        deflicker_strength=s.get("DEFLICKER_STRENGTH", "normal"),
                        offer_srt=s.get("OFFER_SRT", "") != "off"))
    for dev, slot in by_dev.items():
        s = conf[slot]
        cam = ""
        if ".csi-video-" in dev:  # an HDMI bridge that didn't answer (or its connector isn't set up)
            cam = "CAM0" if any(a in dev for a in ("1f00110000.", "3f800000.", "fe800000.")) else "CAM1"
        out.append({"dev": "", "id": dev, "csi": cam, "modes": [], "slot": slot,
                    "label": "HDMI bridge (TC358743) on %s" % cam if cam else os.path.basename(dev),
                    "present": False, "enabled": s.get("ENABLED") == "1", "name": s.get("NAME", ""),
                    "mode": s.get("MODE", ""), "audio_setting": s.get("AUDIO", "auto"),
                    "audio_sync": s.get("AUDIO_SYNC", "on"), "codec": s.get("CODEC", "speedhq"),
                    "range": s.get("RANGE", "full"), "rtp_dest": s.get("RTP_DEST", ""),
                    "srt_url": s.get("SRT_URL", ""), "kbps": s.get("KBPS", ""),
                    "antiflicker": s.get("ANTIFLICKER", ""), "shutter": s.get("SHUTTER", ""),
                    "deflicker": s.get("DEFLICKER", "off"),
                    "deflicker_strength": s.get("DEFLICKER_STRENGTH", "normal"),
                    "offer_srt": s.get("OFFER_SRT", "") != "off"})
    for i in out:
        st = read_kv("%s/in%d.status" % (RUN_DIR, i["slot"])) if i["slot"] else {}
        i["state"] = st.get("state", "") if i["enabled"] else "off"
        i["sdp"] = bool(i["slot"] and i["enabled"] and i["codec"] == "rtp" and
                        os.path.exists("%s/in%d.sdp" % (RUN_DIR, i["slot"])))
        i["live_mode"] = st.get("mode", "")
        i["fps"] = st.get("fps", "")
        i["cam_fps"] = st.get("cam_fps", "")
        i["damaged"] = st.get("damaged", "0")
        i["audio"] = st.get("audio", "") if i["enabled"] else ""
        i["picture"] = st.get("picture", "") if i["enabled"] else ""
    return out


def overlay_status(n):
    """The overlay receiver of output n (the player's out<n>.overlay): state, source, video."""
    st = read_kv("%s/out%d.overlay" % (RUN_DIR, n))
    return {"state": st.get("state", "starting"), "source": st.get("source", ""), "video": st.get("video", "")}


def overlay_text(n):
    st = overlay_status(n)
    return st["state"] + (" · %s" % st["source"] if st["source"] else "") + (" · %s" % st["video"] if st["video"] else "")


def check_overlay(stream, ip, what="overlay"):
    """An error message for an output's overlay (an NDI stream with alpha) and its source IP, or None. what: what
    the messages call it (the mixer's overlay is one too)."""
    if not stream:
        return "A source IP for the %s needs its stream name too." % what if ip else None
    if not valid_name(stream) or len(stream) > 159:
        return "Invalid %s stream name." % what
    if stream.lower().startswith(("rtp://", "srt://")):
        return "The %s must be an NDI stream (H.264 has no transparency)." % what
    if ip:
        try:
            ipaddress.IPv4Address(ip)
        except ValueError:
            return "The %s's source IP must be an IPv4 address, or empty for any host." % what
    return None


def visible_sources():
    out = []
    for line in read_text(RUN_DIR + "/sources").splitlines():
        name, _, url = line.partition("\t")
        if name:
            host = url.rpartition(":")[0] if ":" in url else url
            # "HOST (STREAM)": the host ends at the first " (" - a stream name may have brackets of its own,
            # e.g. a bridge's "HYPERION-BRIDGE (PINDI-4B-1 (Firestick))" (the player splits it the same way).
            m = re.match(r"^(.*?) \((.*)\)$", name)
            out.append({"name": name, "stream": m.group(2) if m else name, "ip": host})
    return out


# ---------------------------------------------------------------- mixer (switcher)

# PINDI_MIXER=1: the device switches between up to MIX_SRC NDI sources; each output's role (PINDI_OUT<n>_MIXER) says
# whether it shows the program, the preview or the multiview. The broker writes the wanted state to CTL_DIR/mixer
# ("program=", "preview=", "overlay=", "blank=", "trans="), the player applies it and writes what it reached to RUN_DIR/mixer. A cut is
# a swap of program and preview, done here: the player only applies states.
MIX_SRC = 10
MIXER_NDI = (("program", "PROGRAM"), ("preview", "PREVIEW"), ("multiview", "MULTIVIEW"))  # its NDI outputs
MIXER_FADES = (500, 750, 1000, 1500, 2000, 3000)  # the AUTO crossfade lengths offered (ms; PINDI_MIXER_FADE_MS)
# Pictures a second of the preview (PINDI_MIXER_PREVIEW_FPS; 0 = as received) and of the multiview's small views
# (PINDI_MIXER_THUMB_FPS): fewer, less work for the CPU.
MIXER_PREVIEW_FPS = ((0, "As received"), (30, "30"), (15, "15"))
MIXER_THUMB_FPS = ((30, "30"), (15, "15"), (10, "10"), (5, "5"))
MIXER_PROGRAM_FPS = ((0, "As received"), (30, "30"))  # the program: screens and NDI (PINDI_MIXER_PROGRAM_FPS)
MIXER_ROLES = [("", "Its own stream (not part of the mixer)"), ("program", "Mixer: program"),
               ("preview", "Mixer: preview"), ("multiview", "Mixer: multiview")]
MIXER_CTL = CTL_DIR + "/mixer"
MIXER_STATE = RUN_DIR + "/mixer"
_mixer_lock = threading.Lock()  # the broker's read, change, write of MIXER_CTL (several clients at once)


def mixer_config(env=None):
    """Mixer mode's settings: on, sources (k, stream, ip, label), overlay stream and IP, each output's role."""
    env = read_env() if env is None else env
    srcs = []
    for k in range(1, MIX_SRC + 1):
        stream = env.get("PINDI_MIXER_SRC%d" % k, "")
        srcs.append({"k": k, "stream": stream, "ip": env.get("PINDI_MIXER_SRC%d_IP" % k, "") if stream else "",
                     "label": env.get("PINDI_MIXER_SRC%d_LABEL" % k, "") if stream else ""})
    roles = {}
    for key, val in env.items():
        m = re.match(r"^PINDI_OUT(\d+)_MIXER$", key)
        if m and val in dict(MIXER_ROLES):
            roles[int(m.group(1))] = val
    fade_ms = _mixer_num(env.get("PINDI_MIXER_FADE_MS") or "1000")
    if fade_ms not in MIXER_FADES:
        fade_ms = 1000
    preview_fps = _mixer_num(env.get("PINDI_MIXER_PREVIEW_FPS") or "30")
    if preview_fps not in dict(MIXER_PREVIEW_FPS):
        preview_fps = 30
    thumb_fps = _mixer_num(env.get("PINDI_MIXER_THUMB_FPS") or "15")
    program_fps = _mixer_num(env.get("PINDI_MIXER_PROGRAM_FPS") or env.get("PINDI_MIXER_NDI_PROGRAM_FPS") or "0")
    if program_fps not in dict(MIXER_PROGRAM_FPS):
        program_fps = 0
    if thumb_fps not in dict(MIXER_THUMB_FPS):
        thumb_fps = 15
    return {"on": env.get("PINDI_MIXER") == "1", "sources": srcs, "overlay": env.get("PINDI_MIXER_OVERLAY", ""),
            "overlay_ip": env.get("PINDI_MIXER_OVERLAY_IP", "") if env.get("PINDI_MIXER_OVERLAY") else "",
            "fade_ms": fade_ms, "preview_fps": preview_fps, "thumb_fps": thumb_fps, "program_fps": program_fps,
            "roles": roles,
            "ndi": {k: env.get("PINDI_MIXER_NDI_" + name, "") != "0" for k, name in MIXER_NDI}}


def mixer_label(s):
    return s["label"] or s["stream"]


def _mixer_kv(text):
    st = {}
    for line in text.splitlines():
        k, sep, v = line.partition("=")
        if sep:
            st[k.strip()] = v
    return st


def _mixer_num(v):
    try:
        return int(str(v).strip())
    except ValueError:
        return 0


def mixer_state(cfg=None):
    """What the mixer shows now: as the player last wrote it, else as last asked for. sources: each set-up source
    with its state (live, no video, connecting, on the network, not found) and video."""
    cfg = mixer_config() if cfg is None else cfg
    used = [s for s in cfg["sources"] if s["stream"]]
    running = player_running()
    st = _mixer_kv(read_text(MIXER_STATE)) if running else {}
    ctl = _mixer_kv(read_text(MIXER_CTL))
    ks = [s["k"] for s in used]
    program = _mixer_num(st.get("program") or ctl.get("program"))
    preview = _mixer_num(st.get("preview") or ctl.get("preview"))
    if program not in ks:
        program = ks[0] if ks else 0
    if preview not in ks:
        preview = ks[1] if len(ks) > 1 else program
    overlay = (st.get("overlay") or ctl.get("overlay") or "0").strip() == "1"
    blank = (st.get("blank") or ctl.get("blank") or "0").strip() == "1"
    freeze = (st.get("freeze") or ctl.get("freeze") or "0").strip() == "1"
    behind = st.get("behind", "0").strip() == "1"  # the Pi can't keep up: preview and multiview slowed down
    sources = []
    for s in used:
        state, _, video = st.get("src%d" % s["k"], "").partition("\t")
        sources.append({"source": s["k"], "stream": s["stream"], "source_ip": s["ip"], "label": mixer_label(s),
                        "state": state or ("player not running" if not running else "starting"), "video": video})
    roles = {n: r for n, r in cfg["roles"].items() if r}
    ndi = {k: _mixer_num(st["ndi_" + k]) if "ndi_" + k in st else None for k, _ in MIXER_NDI if cfg["ndi"][k]}
    return {"on": cfg["on"] and bool(used) and (bool(roles) or bool(ndi)), "program": program, "preview": preview,
            "overlay": overlay, "overlay_stream": cfg["overlay"], "blank": blank, "freeze": freeze, "behind": behind,
            "sources": sources,
            "outputs": {str(n): r for n, r in sorted(roles.items())}, "ndi": ndi, "player": running}


def _mixer_bool(v):
    if isinstance(v, bool):
        return v
    v = str(v).strip().lower()
    if v in ("1", "true", "on", "yes"):
        return True
    if v in ("0", "false", "off", "no", ""):
        return False
    raise ValueError(v)


def mixer_apply(data):
    """Broker: a change to what the mixer shows. data: preview, program (source numbers), cut or auto (swap the
    two: at once, or by a crossfade), overlay and blank (true, false or "toggle"), applied in that order. Returns
    (code, result)."""
    cfg = mixer_config()
    ks = [s["k"] for s in cfg["sources"] if s["stream"]]
    if not (cfg["on"] and ks and (any(cfg["roles"].values()) or any(cfg["ndi"].values()))):
        return 409, {"error": "Mixer mode is off (or has no sources or outputs set up)."}
    with _mixer_lock:
        cur = mixer_state(cfg)
        ctl = _mixer_kv(read_text(MIXER_CTL))
        # What the player shows (it may have been changed on the Stream Deck), unless the last wish written is newer:
        # the player hasn't taken it yet.
        try:
            pending = not cur["player"] or os.stat(MIXER_CTL).st_mtime_ns >= os.stat(MIXER_STATE).st_mtime_ns
        except OSError:
            pending = True
        base = dict(cur)
        if pending:
            for key in ("program", "preview"):
                if _mixer_num(ctl.get(key)) in ks:
                    base[key] = _mixer_num(ctl.get(key))
            for key in ("overlay", "blank", "freeze"):
                if key in ctl:
                    base[key] = ctl[key].strip() == "1"
        program, preview, overlay, blank = base["program"], base["preview"], base["overlay"], base["blank"]
        freeze = base["freeze"]
        trans = _mixer_num(ctl.get("trans"))
        for key in ("preview", "program"):
            if key in data and data[key] not in (None, ""):
                k = _mixer_num(data[key])
                if k not in ks:
                    return 400, {"error": "%s: no source %s is set up (sources: %s)." % (
                        key, data[key], ", ".join(str(x) for x in ks))}
                if key == "preview":
                    preview = k
                else:
                    program = k
        try:
            cut = _mixer_bool(data.get("cut", False))
            auto = _mixer_bool(data.get("auto", False))
            g = data.get("overlay")
            if g is not None and g != "":
                overlay = not overlay if str(g).lower() == "toggle" else _mixer_bool(g)
            b = data.get("blank")
            if b is not None and b != "":
                blank_was = blank
                blank = not blank if str(b).lower() == "toggle" else _mixer_bool(b)
                if blank and not blank_was:
                    freeze = False  # BLANK ends a freeze (as in the player)
            z = data.get("freeze")
            if z is not None and z != "":
                freeze = not freeze if str(z).lower() == "toggle" else _mixer_bool(z)
        except ValueError:
            return 400, {"error": "cut, auto, overlay, blank and freeze must be true or false (overlay, blank and "
                                  "freeze may also be \"toggle\")."}
        if cut or auto:
            program, preview = preview, program
            freeze = False  # a new program ends a freeze
        if auto:
            trans += 1  # a new number: the player crossfades to this program
        if program != base["program"]:
            freeze = False
        write_atomic(MIXER_CTL, "program=%d\npreview=%d\noverlay=%d\nblank=%d\nfreeze=%d\ntrans=%d\n" % (
            program, preview, 1 if overlay else 0, 1 if blank else 0, 1 if freeze else 0, trans))
    return 200, {"ok": True, "program": program, "preview": preview, "overlay": overlay, "blank": blank,
                 "freeze": freeze}


def check_mixer_source(stream, ip, label, k):
    """An error message for mixer source k (an NDI stream), or None."""
    if not stream:
        return "Source %d: a source IP or label needs its stream name too." % k if ip or label else None
    if not valid_name(stream) or len(stream) > 159:
        return "Source %d: invalid stream name." % k
    if stream.lower().startswith(("rtp://", "srt://")):
        return "Source %d: mixer sources are NDI streams." % k
    if label and (not valid_name(label) or len(label) > 40):
        return "Source %d: the label may have at most 40 characters." % k
    if ip:
        try:
            ipaddress.IPv4Address(ip)
        except ValueError:
            return "Source %d: the source IP must be an IPv4 address, or empty for any host." % k
    return None


def mixer_settings_html(hidden, outs, srcs):
    """The dashboard's Mixer tab: mixer mode on or off, the sources, the overlay and each output's role."""
    cfg = mixer_config()
    roles = dict(cfg["roles"])
    if not any(roles.values()):  # a first set-up: program on the first output, multiview on the second
        for o, role in zip(outs, ("program", "multiview")):
            roles[o["n"]] = role
    rows = "".join(
        '<tr><td class="mix-k">%d</td><td><input type="text" name="src%d" value="%s" placeholder="Stream name" '
        'maxlength="159" list="mix-src" aria-label="Source %d stream name"></td><td><input type="text" '
        'name="src%d_ip" value="%s" placeholder="Any host" maxlength="15" aria-label="Source %d IP"></td><td>'
        '<input type="text" name="src%d_label" value="%s" placeholder="Label" maxlength="40" '
        'aria-label="Source %d label"></td></tr>' % (
            s["k"], s["k"], esc(s["stream"]), s["k"], s["k"], esc(s["ip"]), s["k"], s["k"], esc(s["label"]),
            s["k"]) for s in cfg["sources"])
    role_fields = "".join(
        '<div><label>Output %d &middot; %s</label><select name="role%d">%s</select></div>' % (
            o["n"], esc(o["connector"]), o["n"], "".join(
                '<option value="%s"%s>%s</option>' % (v, " selected" if roles.get(o["n"], "") == v else "", t)
                for v, t in MIXER_ROLES)) for o in outs) or '<p class="hint">No display outputs reported.</p>'
    st = mixer_state(cfg)
    status = ('<p class="status">On: program <b>%s</b>, preview <b>%s</b>, overlay %s. '
              '<a class="button" href="/mixer">Open the mixer</a></p>' % (
                  esc(next((s["label"] for s in st["sources"] if s["source"] == st["program"]), "-")),
                  esc(next((s["label"] for s in st["sources"] if s["source"] == st["preview"]), "-")),
                  "on" if st["overlay"] else "off") if st["on"] else
              '<p class="hint">Mixer mode is off: every output plays its own stream.</p>')
    return (
        '<section class="card" id="mixer" data-pane="mixer"><h2>Mixer <span class="badge%s">%s</span></h2>%s'
        '<form method="post" action="/mixer">%s'
        '<label class="check"><input type="checkbox" name="on" value="1"%s> Mixer mode '
        '<span class="hint">(switch between the sources below; the outputs show the program, preview or '
        'multiview)</span></label>'
        '<h3 class="group">Sources</h3><table class="mix-srcs"><tbody>%s</tbody></table>'
        '<datalist id="mix-src">%s</datalist>'
        '<p class="hint">Empty IP = any host. The label is what the mixer and the multiview show (else the stream '
        'name). NDI streams only.</p>'
        '<h3 class="group">Overlay</h3><div class="row"><div><label>Overlay stream (optional)</label>'
        '<input type="text" name="overlay" value="%s" placeholder="None" maxlength="159" list="mix-src"></div>'
        '<div><label>Overlay source IP</label><input type="text" name="overlay_ip" value="%s" placeholder="Any" '
        'maxlength="15"></div></div><p class="hint">Shown over the program when switched on in the mixer: a '
        'stream with an alpha channel, like an output&#39;s own overlay.</p>'
        '<h3 class="group">Crossfade</h3><div class="row"><div><label>AUTO crossfade length</label>'
        '<select name="fade_ms">%s</select></div></div>'
        '<h3 class="group">Frame rates</h3><div class="row"><div><label>Preview (pictures a second)</label>'
        '<select name="preview_fps">%s</select></div><div><label>Multiview small views</label>'
        '<select name="thumb_fps">%s</select></div><div><label>Program (screens and NDI PROGRAM)</label>'
        '<select name="program_fps">%s</select></div></div><p class="hint">Fewer pictures a second take less of '
        'the CPU. Program at 30: a 60p source goes out as 1080p30 and costs half; the sound is unchanged.</p>'
        '<h3 class="group">Outputs</h3><div class="row">%s</div>'
        '<h3 class="group">NDI outputs</h3>%s'
        '<p class="hint">Sent on the network as &ldquo;%s (PROGRAM)&rdquo; and so on, for a recorder, a stream or '
        'another screen: program with the overlay and the sound, preview, multiview. Each is compressed only '
        'while something receives it.</p>'
        '<details class="more"><summary>More info</summary><p class="hint">Program is what goes on air; preview '
        'is the source a cut puts on air next; the multiview shows every source in a grid (from their '
        'low-bandwidth streams), the program framed in red and the preview in green. An output with a mixer role '
        'ignores its own stream settings; one without plays its own stream as usual. A cut is instant: program and '
        'preview are both received in full all the time. Saving switches on the outputs given a role, and '
        'restarts the player.</p></details>'
        '<button>Save mixer</button></form></section>' % (
            " on" if st["on"] else "", "on" if st["on"] else "off", status, hidden, " checked" if cfg["on"] else "",
            rows, "".join('<option value="%s">%s</option>' % (esc(x["stream"]), esc(x["name"])) for x in srcs),
            esc(cfg["overlay"]), esc(cfg["overlay_ip"]), "".join(
                '<option value="%d"%s>%s s</option>' % (v, " selected" if v == cfg["fade_ms"] else "",
                                                       ("%.2f" % (v / 1000)).rstrip("0").rstrip("."))
                for v in MIXER_FADES), "".join(
                '<option value="%d"%s>%s</option>' % (v, " selected" if v == cfg["preview_fps"] else "", t)
                for v, t in MIXER_PREVIEW_FPS), "".join(
                '<option value="%d"%s>%s</option>' % (v, " selected" if v == cfg["thumb_fps"] else "", t)
                for v, t in MIXER_THUMB_FPS), "".join(
                '<option value="%d"%s>%s</option>' % (v, " selected" if v == cfg["program_fps"] else "", t)
                for v, t in MIXER_PROGRAM_FPS), role_fields, "".join(
                '<label class="check"><input type="checkbox" name="ndi_%s" value="1"%s> %s%s</label>' % (
                    k, " checked" if cfg["ndi"][k] else "", name,
                    "" if not st["on"] or st["ndi"].get(k) is None else
                    ' <span class="hint">(%d receiving)</span>' % st["ndi"][k]) for k, name in MIXER_NDI),
            esc(ndi_host_name())))


def mixer_page(session):
    """The control page: program and preview buses, cut, overlay. Its script (MIXER_JS) keeps it up to date."""
    st = mixer_state()
    if not st["on"]:
        body = ('<section class="card"><h2>Mixer</h2><p>Mixer mode is off, or has no sources or outputs set up.</p>'
                '<a class="button" href="/#mixer">Set up the mixer</a></section>')
        return page("Mixer", body, session["user"], session["csrf"])

    def bus(name):
        return "".join(
            '<button type="button" class="mix-src" data-bus="%s" data-src="%d" title="%s"><span class="mix-n">%d'
            '</span><span class="mix-label">%s</span><span class="mix-state" data-state="%d">%s</span></button>' % (
                name, s["source"], esc(s["stream"]), s["source"], esc(s["label"]), s["source"], esc(s["state"]))
            for s in st["sources"])
    body = (
        '<div id="mixer" data-csrf="%s"><div class="mix-top"><h2>Mixer</h2><span class="mix-msg" id="mix-msg" '
        'role="status"></span><span class="mix-behind" id="mix-behind" hidden>The Pi is behind: preview and '
        'multiview slowed down</span><a href="/#mixer" class="mix-setup">Set up</a></div>'
        '<div class="mix-bus"><h3>Program</h3><div class="mix-row" data-row="program">%s</div></div>'
        '<div class="mix-bus"><h3>Preview</h3><div class="mix-row" data-row="preview">%s</div></div>'
        '<div class="mix-actions"><button type="button" class="mix-cut" id="mix-cut">CUT</button>'
        '<button type="button" class="mix-auto" id="mix-auto">AUTO</button>'
        '<button type="button" class="mix-ovl" id="mix-ovl"%s>Overlay</button>'
        '<button type="button" class="mix-blank" id="mix-blank">BLANK</button>'
        '<button type="button" class="mix-freeze" id="mix-freeze">FREEZE</button></div>'
        '<p class="hint">Keys: 1&ndash;9 and 0 (10) preview, with Shift program; Space or Enter cut, A auto '
        '(crossfade), O overlay, B blank (program black and silent), F freeze (program picture held, sound '
        'on).%s</p>'
        '</div>' % (session["csrf"], bus("program"), bus("preview"),
                    "" if st["overlay_stream"] else " disabled title=\"No overlay stream set up\"",
                    "" if st["player"] else ' <span class="warn">The player is not running.</span>'))
    return page("Mixer", body, session["user"], session["csrf"], script="/mixer.js", wide=True)


# The control page's script. A click or key posts the change to /mixer/set and shows the state that comes back;
# the state is also fetched every second, so the page follows changes made elsewhere (another browser, the API).
MIXER_JS = """
(function(){var root=document.getElementById('mixer');if(!root)return;var csrf=root.dataset.csrf,busy=false,
msg=document.getElementById('mix-msg'),cut=document.getElementById('mix-cut'),ovl=document.getElementById('mix-ovl'),
auto=document.getElementById('mix-auto'),blank=document.getElementById('mix-blank'),
frz=document.getElementById('mix-freeze'),behind=document.getElementById('mix-behind');
function show(d){if(!d||d.program==null)return;root.querySelectorAll('.mix-src').forEach(function(b){var k=+b.dataset.src;
b.classList.toggle('on',b.dataset.bus==='program'?k===d.program:k===d.preview);});
ovl.classList.toggle('on',!!d.overlay);ovl.setAttribute('aria-pressed',d.overlay?'true':'false');
blank.classList.toggle('on',!!d.blank);blank.setAttribute('aria-pressed',d.blank?'true':'false');
frz.classList.toggle('on',!!d.freeze);frz.setAttribute('aria-pressed',d.freeze?'true':'false');
frz.textContent=d.freeze?'FROZEN':'FREEZE';behind.hidden=!d.behind;
(d.sources||[]).forEach(function(s){root.querySelectorAll('[data-state="'+s.source+'"]').forEach(function(el){
el.textContent=s.state;el.className='mix-state'+(s.state==='live'?' live':'');});});}
function say(t){msg.textContent=t||'';}
function send(p){if(busy)return;busy=true;var f=new URLSearchParams(p);f.set('csrf',csrf);
fetch('/mixer/set',{method:'POST',credentials:'same-origin',body:f}).then(function(r){
if(r.redirected||r.status===401){location.href='/login?next=/mixer';return null;}
return r.json().then(function(d){if(!r.ok){say(d.error||('Error '+r.status));return null;}say('');return d;});})
.then(function(d){if(d)show(d);}).catch(function(){say('No answer from the device.');})
.then(function(){busy=false;});}
function poll(){if(document.hidden)return;fetch('/mixer/state',{credentials:'same-origin'}).then(function(r){
if(r.status===401){location.href='/login?next=/mixer';return null;}return r.ok?r.json():null;})
.then(function(d){if(d&&!busy)show(d);}).catch(function(){});}
root.addEventListener('click',function(e){var b=e.target.closest('.mix-src');if(b){var p={};p[b.dataset.bus]=b.dataset.src;send(p);}});
cut.addEventListener('click',function(){send({cut:'1'});});
ovl.addEventListener('click',function(){send({overlay:'toggle'});});
auto.addEventListener('click',function(){send({auto:'1'});});
blank.addEventListener('click',function(){send({blank:'toggle'});});
frz.addEventListener('click',function(){send({freeze:'toggle'});});
document.addEventListener('keydown',function(e){if(e.ctrlKey||e.altKey||e.metaKey||/^(INPUT|SELECT|TEXTAREA)$/.test(e.target.tagName))return;
var m=/^Digit([0-9])$/.exec(e.code);if(m){e.preventDefault();var p={};p[e.shiftKey?'program':'preview']=m[1]==='0'?'10':m[1];send(p);return;}
if(e.code==='Space'||e.code==='Enter'||e.code==='NumpadEnter'){e.preventDefault();send({cut:'1'});return;}
if(e.code==='KeyA'){e.preventDefault();send({auto:'1'});return;}
if(e.code==='KeyB'){e.preventDefault();send({blank:'toggle'});return;}
if(e.code==='KeyF'){e.preventDefault();send({freeze:'toggle'});return;}
if(e.code==='KeyO'&&!ovl.disabled){e.preventDefault();send({overlay:'toggle'});}});
poll();setInterval(poll,1000);document.addEventListener('visibilitychange',poll);})();
"""


# ---------------------------------------------------------------- remote control over HDMI-CEC (experimental)

# The TV remote's buttons, mapped per output. Read by the player (group pindi-media), which notices a change by
# itself: saving the mappings restarts nothing. One line per mapping, tab separated (see cec_thread in the player).
CEC_REMOTE_FILE = "/etc/pindi/cec-remote.v1"
CEC_MAX_KEYS, CEC_MAX_CHANNELS = 128, 64
CEC_ACTIONS = [("next", "Next source"), ("previous", "Previous source"), ("source", "Show a source&hellip;"),
               ("home", "Saved source (home)"), ("blank", "Blank (black, sound off)"),
               ("splash", "Splash screen (sound off)")]
# HDMI-CEC "User Control" codes (CEC 1.4, table 27): what the TV sends for each button it passes on.
CEC_KEY_NAMES = {
    0x00: "Select / OK", 0x01: "Up", 0x02: "Down", 0x03: "Left", 0x04: "Right", 0x05: "Right-Up",
    0x06: "Right-Down", 0x07: "Left-Up", 0x08: "Left-Down", 0x09: "Root menu", 0x0A: "Setup menu",
    0x0B: "Contents menu", 0x0C: "Favorite menu", 0x0D: "Back / Exit", 0x10: "Media top menu",
    0x11: "Media context menu", 0x1D: "Number entry mode", 0x1E: "11", 0x1F: "12",
    **{0x20 + d: str(d) for d in range(10)},
    0x2A: "Dot", 0x2B: "Enter", 0x2C: "Clear", 0x2F: "Next favorite", 0x30: "Channel up", 0x31: "Channel down",
    0x32: "Previous channel", 0x33: "Sound select", 0x34: "Input select", 0x35: "Display information",
    0x36: "Help", 0x37: "Page up", 0x38: "Page down", 0x40: "Power", 0x41: "Volume up", 0x42: "Volume down",
    0x43: "Mute", 0x44: "Play", 0x45: "Stop", 0x46: "Pause", 0x47: "Record", 0x48: "Rewind",
    0x49: "Fast forward", 0x4A: "Eject", 0x4B: "Skip forward", 0x4C: "Skip back", 0x4D: "Stop record",
    0x4E: "Pause record", 0x50: "Angle", 0x51: "Subtitles", 0x52: "Video on demand", 0x53: "Guide (EPG)",
    0x54: "Timer", 0x55: "Initial configuration", 0x56: "Broadcast type", 0x57: "Sound presentation",
    0x60: "Play function", 0x61: "Pause-play function", 0x62: "Record function", 0x63: "Pause-record function",
    0x64: "Stop function", 0x65: "Mute function", 0x66: "Restore volume", 0x67: "Tune function",
    0x68: "Select media", 0x69: "Select A/V input", 0x6A: "Select audio input", 0x6B: "Power toggle",
    0x6C: "Power off", 0x6D: "Power on", 0x71: "Blue (F1)", 0x72: "Red (F2)", 0x73: "Green (F3)",
    0x74: "Yellow (F4)", 0x75: "F5", 0x76: "Data",
}


def cec_key_name(code):
    """'Up (0x01)'."""
    return "%s (0x%02x)" % (CEC_KEY_NAMES.get(code, "Button"), code)


def read_cec_remote(text=None):
    """{output: {"keys": [{"code", "action", "stream", "ip"}], "channels": [{"stream", "ip"}]}}"""
    out = {}
    for line in (read_text(CEC_REMOTE_FILE) if text is None else text).splitlines():
        f = line.split("\t")
        if line.startswith("#") or len(f) < 3 or not f[0].isdigit():
            continue
        o = out.setdefault(int(f[0]), {"keys": [], "channels": []})
        if f[1] == "key" and len(f) >= 4 and re.match(r"^[0-9a-fA-F]{1,2}$", f[2]) and f[3] in dict(CEC_ACTIONS):
            o["keys"].append({"code": int(f[2], 16), "action": f[3], "stream": f[4] if len(f) > 4 else "",
                              "ip": f[5] if len(f) > 5 else ""})
        elif f[1] == "channel" and f[2]:
            o["channels"].append({"stream": f[2], "ip": f[3] if len(f) > 3 else ""})
    return out


def cec_remote_text(remote):
    lines = ["# PiNDI remote control over HDMI-CEC: written by the web interface. Tab separated:",
             "# <output> key <code> <action> [<stream> <source IP>]  /  <output> channel <stream> <source IP>"]
    for n in sorted(remote):
        for k in remote[n]["keys"]:
            lines.append("\t".join([str(n), "key", "%02x" % k["code"], k["action"], k["stream"], k["ip"]]))
        for c in remote[n]["channels"]:
            lines.append("\t".join([str(n), "channel", c["stream"], c["ip"]]))
    return "\n".join(lines) + "\n"


def check_cec_remote(remote):
    """An error message for mappings (from the form or a backup), or None."""
    for n, o in remote.items():
        if len(o["keys"]) > CEC_MAX_KEYS or len(o["channels"]) > CEC_MAX_CHANNELS:
            return "Output %d: at most %d buttons and %d channels." % (n, CEC_MAX_KEYS, CEC_MAX_CHANNELS)
        seen = set()
        for k in o["keys"]:
            if k["code"] in seen:
                return "Output %d: %s is mapped twice." % (n, cec_key_name(k["code"]))
            seen.add(k["code"])
            if k["action"] == "source" and not k["stream"]:
                return "Output %d: %s shows a source: which one?" % (n, cec_key_name(k["code"]))
        for e in o["keys"] + o["channels"]:
            if e["stream"] and check_stream(e["stream"]):
                return "Output %d: %s: %s" % (n, e["stream"], check_stream(e["stream"]))
            if e["ip"]:
                try:
                    ipaddress.IPv4Address(e["ip"])
                except ValueError:
                    return "Output %d: %s is not an IPv4 address." % (n, e["ip"])
    return None


def write_cec_remote(remote):
    remote = {n: o for n, o in remote.items() if o["keys"] or o["channels"]}
    if not remote:
        try:
            os.remove(CEC_REMOTE_FILE)
        except OSError:
            pass
        return
    os.makedirs(os.path.dirname(CEC_REMOTE_FILE), exist_ok=True)
    write_atomic(CEC_REMOTE_FILE, cec_remote_text(remote), 0o640, MEDIA_GROUP)


def cec_status(n):
    """The player's remote-control state of output n: state, seq (buttons received), key (the last), hold."""
    st = read_kv("%s/out%d.cec" % (RUN_DIR, n))
    key = st.get("key", "")
    code = int(key, 16) if re.match(r"^[0-9a-f]{2}$", key) else None
    hold = {"blank": "blanked", "splash": "showing the splash screen"}.get(st.get("hold", ""), "")
    text = st.get("state", "")
    if text and code is not None:
        text += " · last button: " + cec_key_name(code)
    if text and hold:
        text += " · " + hold
    return {"state": st.get("state", ""), "seq": st.get("seq", ""), "key": key,
            "name": cec_key_name(code) if code is not None else "", "text": text or "starting"}


def act_cec_remote(form):
    """The remote's button mappings and channel list of one output (no restart: the player rereads them)."""
    try:
        n = int(form.get("n", ""))
    except ValueError:
        return ("err", "Unknown output.")
    if n not in [o["n"] for o in outputs()]:
        return ("err", "Unknown output.")
    keys = []
    rows = sorted(int(m.group(1)) for m in (re.match(r"^key_(\d{1,4})$", k) for k in form) if m)
    for i in rows:
        code, action = form.get("key_%d" % i, "").strip().lower(), form.get("action_%d" % i, "")
        if not code:
            continue  # a row added but no button learned
        if not re.match(r"^[0-9a-f]{2}$", code) or action not in dict(CEC_ACTIONS):
            return ("err", "Invalid button mapping.")
        keys.append({"code": int(code, 16), "action": action,
                     "stream": form.get("stream_%d" % i, "").strip() if action == "source" else "",
                     "ip": form.get("ip_%d" % i, "").strip() if action == "source" else ""})
    channels = []
    for line in form.get("channels", "").splitlines():
        line = line.strip()
        if not line:
            continue
        stream, sep, ip = line.rpartition(" @ ")
        if not sep or not re.match(r"^\d+\.\d+\.\d+\.\d+$", ip.strip()):
            stream, ip = line, ""
        channels.append({"stream": stream.strip(), "ip": ip.strip()})
    remote = read_cec_remote()
    remote[n] = {"keys": keys, "channels": channels}
    err = check_cec_remote({n: remote[n]})
    if err:
        return ("err", err)
    write_cec_remote(remote)
    log("output %d: remote control: %d button%s mapped, %d channel%s" % (
        n, len(keys), "" if len(keys) == 1 else "s", len(channels), "" if len(channels) == 1 else "s"))
    return ("ok", "Output %d: remote buttons saved (%d mapped)." % (n, len(keys)))


# ---------------------------------------------------------------- recording to a USB drive

REC_MOUNT = "/media/pindi"
USB_STATE = "/run/pindi-usb/drive"  # written by pindi-usb (root) while a drive is mounted for recordings


def size_text(b):
    b = float(b or 0)
    for unit in ("bytes", "KB", "MB", "GB"):
        if b < 1000:
            return ("%.0f %s" if unit in ("bytes", "KB") or b >= 100 else "%.1f %s") % (b, unit)
        b /= 1000
    return "%.1f TB" % b


def recording():
    """The drive (pindi-usb) and what each configured input records (pindi-recorder's status files)."""
    env = read_env()
    drive = read_kv(USB_STATE) if os.path.exists(USB_STATE) else {}
    st = read_kv(RUN_DIR + "/rec.status") if drive else {}
    on = env.get("PINDI_REC") != "0"
    enc = h264_encoder()
    if not enc:
        state = "not available: recording needs the hardware H.264 encoder of a Pi 3 or 4"
    elif not on:
        state = "off"
    elif not drive:
        state = "no USB drive: plug one in to record"
    else:
        state = st.get("state") or "starting"
    if drive:
        free, total = int(st.get("free") or 0), int(st.get("total") or drive.get("size") or 0)
        name = drive.get("model") or "USB drive"
        if drive.get("label"):
            name += " “%s”" % drive["label"]
        fs = {"vfat": "FAT32", "exfat": "exFAT", "ntfs": "NTFS"}.get(drive.get("type"), drive.get("type", ""))
        drive_text = "%s, %s%s" % (name, fs, ", %s free of %s" % (size_text(free), size_text(total)) if total else "")
    else:
        drive_text = "none"
    ins = []
    for slot, conf in sorted(configured_inputs(env).items()):
        enabled = conf.get("ENABLED") == "1"
        record = conf.get("RECORD") != "0"
        rs = read_kv("%s/in%d.rec" % (RUN_DIR, slot)) if drive and enabled and record and on else {}
        text = rs.get("state", "")
        if rs.get("file") and text.startswith("recording"):
            text += " · %s · %s" % (rs["file"], size_text(rs.get("bytes")))
            if rs.get("kbps") not in ("", "0"):
                text += " · %.1f Mbit/s" % (float(rs["kbps"]) / 1000)
        elif not enabled:
            text = "not recorded: the input is switched off"
        elif not record:
            text = "not recorded"
        elif not text:
            text = state if not drive or not on else "starting"
        ins.append({"slot": slot, "name": conf.get("NAME") or default_in_stream(slot), "enabled": enabled,
                    "record": record, "state": text, "file": rs.get("file", ""), "bytes": int(rs.get("bytes") or 0),
                    "seconds": int(rs.get("seconds") or 0)})
    return {"on": on, "kbps": env.get("PINDI_REC_KBPS", ""), "encoder": enc, "drive": drive, "drive_text": drive_text,
            "state": state, "free": int(st.get("free") or 0) if drive else 0, "inputs": ins}


def restart_recorder():
    """The recorder reads its settings at start: started again while a drive is mounted."""
    if os.path.exists(USB_STATE):
        run("systemctl", "restart", "pindi-recorder.service")


# ---------------------------------------------------------------- sessions

class Sessions:
    def __init__(self):
        self.lock = threading.Lock()
        self.items = {}

    def create(self, user):
        token = secrets.token_urlsafe(32)
        with self.lock:
            now = time.time()
            for t in [t for t, s in self.items.items() if s["expires"] <= now]:
                del self.items[t]
            self.items[token] = {"user": user, "csrf": secrets.token_urlsafe(24),
                                 "expires": time.time() + SESSION_TTL, "flash": None}
        return token

    def get(self, token):
        with self.lock:
            s = self.items.get(token or "")
            if s and s["expires"] > time.time():
                s["expires"] = time.time() + SESSION_TTL
                return s
            self.items.pop(token or "", None)
            return None

    def drop(self, token):
        with self.lock:
            self.items.pop(token or "", None)

    def drop_user(self, user, keep=None):
        """Sign user out everywhere except the session keep (after a password change)."""
        with self.lock:
            for t in [t for t, s in self.items.items() if s["user"] == user and s is not keep]:
                del self.items[t]


SESSIONS = Sessions()

WELL_KNOWN_PASSWORDS = {"pindi", "raspberry", "password", "admin", "1234", "12345678", "pi"}


class Lockout:
    """After limit failures for one key within 10 minutes, that key must wait 10 minutes."""
    WINDOW, PENALTY = 600, 600

    def __init__(self, limit, what):
        self.limit, self.what = limit, what
        self.lock = threading.Lock()
        self.fails = {}  # key -> [timestamps]
        self.until = {}  # key -> locked until

    def blocked(self, key):
        with self.lock:
            return max(0, int(self.until.get(key, 0) - time.time()))

    def failure(self, key):
        now = time.time()
        with self.lock:
            for old in [a for a, t in self.until.items() if t < now]:  # forget served lockouts
                del self.until[old]
            for old in [a for a, f in self.fails.items() if now - f[-1] >= self.WINDOW]:
                del self.fails[old]
            recent = [t for t in self.fails.get(key, []) if now - t < self.WINDOW] + [now]
            self.fails[key] = recent
            if len(recent) >= self.limit:
                self.until[key] = now + self.PENALTY
                self.fails.pop(key, None)
                log("login: %s locked out for %d s after %d failures" % (self.what(key), self.PENALTY, self.limit))

    def success(self, key):
        with self.lock:
            self.fails.pop(key, None)


# Sign-ins are locked per address and user name: someone guessing (or deliberately failing) from an address
# shared with others (NAT) blocks only that name from there, not every user behind it. A wider limit per
# address stops guessing across many names. API tokens are 192-bit random values that can't be guessed, so
# wrong ones are only slowed down, never locked out: a valid token always works.
LOGIN_LOCK = Lockout(5, lambda k: "%s from %s" % (k[1], k[0]))
ADDRESS_LOCK = Lockout(30, lambda k: "every user from %s" % k)


# ---------------------------------------------------------------- pages

CSS = """
:root{--bg:#0b0f14;--card:#141b23;--line:#253140;--text:#e6edf3;--muted:#8b98a5;--accent:#2bb3a3;
--accent2:#1d6f8f;--bad:#e5534b;--ok:#3fb950;--warn:#d29922;color-scheme:dark}
a{color:var(--accent)}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text);
font:15px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
header{display:flex;align-items:center;justify-content:space-between;gap:12px;padding:14px 20px;
border-bottom:1px solid var(--line)}header h1{margin:0;font-size:20px;letter-spacing:.5px}
header h1 span{color:var(--accent)}header h1 small.device{font-size:14px;font-weight:400;
color:var(--muted);margin-left:8px;letter-spacing:0}header .who{color:var(--muted);font-size:13px}
main{max-width:860px;margin:0 auto;padding:16px}
.card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:16px 18px;margin:0 0 16px}
.card h2{margin:0 0 12px;font-size:16px}
dl{display:grid;grid-template-columns:max-content 1fr;gap:6px 16px;margin:0}dt{color:var(--muted)}dd{margin:0;word-break:break-all}
label{display:block;margin:10px 0 4px;color:var(--muted);font-size:13px}
input[type=text],input[type=password],input[type=number],input[type=time],select,textarea{width:100%;padding:9px 10px;border-radius:7px;border:1px solid var(--line);
background:#0d1319;color:var(--text);font:inherit}
option:disabled{color:var(--muted)}
input:focus{outline:2px solid var(--accent2);border-color:var(--accent2)}
.row{display:grid;grid-template-columns:1fr 1fr;gap:0 14px}[hidden]{display:none!important}
.radio{display:flex;gap:18px;margin:4px 0 4px}.radio label{display:flex;gap:6px;align-items:center;margin:0;color:var(--text);font-size:15px}
button{margin-top:14px;padding:9px 16px;border:0;border-radius:7px;background:var(--accent2);color:#fff;font:inherit;cursor:pointer}
button:hover{filter:brightness(1.15)}button.secondary{background:#2a3644}button.danger{background:#8e2c27}
button.small{margin:0;padding:4px 10px;font-size:13px}
.hint{color:var(--muted);font-size:13px;margin:6px 0 0}
.msg{padding:10px 14px;border-radius:8px;margin:0 0 16px;border:1px solid}
.msg.ok{border-color:var(--ok);background:#12261a}.msg.err{border-color:var(--bad);background:#2a1414}
.msg.warn{border-color:var(--warn);background:#2a2210}
table{width:100%;border-collapse:collapse;font-size:14px}td{padding:6px 4px;border-top:1px solid var(--line)}
td:last-child{text-align:right}.state{font-weight:600}.state.playing{color:var(--ok)}.state.onair{color:#fff;background:var(--bad);padding:0 6px;border-radius:4px}
.login{max-width:360px;margin:12vh auto}
.badge{font-size:12px;font-weight:400;padding:2px 9px;border-radius:10px;background:#2a3644;color:var(--muted);
margin-left:6px;vertical-align:middle}.badge.on{background:#12261a;color:var(--ok)}
label.check{display:flex;gap:8px;align-items:center;color:var(--text);font-size:15px;margin:12px 0 0}
label.check .hint{margin:0}
.sub{border-top:1px solid var(--line);padding:12px 0 4px}.sub:first-of-type{border-top:0}
.sub h3{margin:0 0 2px;font-size:15px}.sub p{margin:4px 0}
.card dl{margin-bottom:6px}.warn{color:var(--warn)}.hint.block{display:block;margin-top:2px}
form.inline{display:inline}
.buttons{display:flex;flex-wrap:wrap;gap:8px;margin:12px 0 0}.buttons button,.buttons .button{margin:0}
a.button{display:inline-block;padding:9px 16px;border-radius:7px;background:var(--accent2);color:#fff;
text-decoration:none}a.button.secondary{background:#2a3644}a.button:hover{filter:brightness(1.15)}
input[type=file]{color:var(--muted);font:inherit;margin:4px 0}button:disabled{opacity:.5;cursor:default}
pre.log{background:#0d1319;border:1px solid var(--line);border-radius:7px;padding:10px;overflow:auto;
max-height:70vh;font:12px/1.4 ui-monospace,Consolas,monospace;white-space:pre-wrap;word-break:break-all}
nav.top a{color:var(--accent);margin-right:14px}
code{font:13px ui-monospace,Consolas,monospace;background:#0d1319;padding:1px 5px;border-radius:4px;
word-break:break-all}
nav.tabs{display:flex;gap:2px;margin:0 0 16px;border-bottom:1px solid var(--line);overflow-x:auto}
nav.tabs a{padding:8px 14px;margin-bottom:-1px;color:var(--muted);text-decoration:none;white-space:nowrap;
border-bottom:2px solid transparent}nav.tabs a:hover{color:var(--text)}
nav.tabs a.on{color:var(--text);border-bottom-color:var(--accent)}
details.cfg{border-top:1px solid var(--line);margin-top:12px;padding-top:10px}
details.cfg>summary,details.more>summary{cursor:pointer;list-style:none}
details.cfg>summary::-webkit-details-marker,details.more>summary::-webkit-details-marker{display:none}
details.cfg>summary{color:var(--accent);font-size:14px}
details.cfg>summary:before,details.more>summary:before{content:"\\25B8  "}
details.cfg[open]>summary:before,details.more[open]>summary:before{content:"\\25BE  "}
details.more{margin:6px 0 0}details.more>summary{display:inline-block;color:var(--muted);font-size:13px}
details.more[open]>summary{margin-bottom:2px}
.status{margin:4px 0}.status .hint{margin:0}
h3.group{margin:18px 0 0;font-size:13px;text-transform:uppercase;letter-spacing:.6px;color:var(--accent)}
details.card>summary{cursor:pointer;list-style:none}details.card>summary::-webkit-details-marker{display:none}
details.card>summary h2{display:inline;margin:0}details.card>summary:before{content:"\\25B8  ";color:var(--muted)}
details.card[open]>summary:before{content:"\\25BE  "}details.card[open]>summary{margin-bottom:12px}
html{scroll-behavior:smooth}section.card,details.card{scroll-margin-top:12px}
.preview{float:right;margin:0 0 10px 14px;width:240px}.thumb{width:100%;border-radius:6px;border:1px solid var(--line);
background:#000;display:block;min-height:40px}.thumb.none{visibility:hidden}
@media(max-width:600px){.preview{float:none;width:100%;margin:0 0 10px}}
.card:after{content:"";display:table;clear:both}
.cec-row{display:flex;flex-wrap:wrap;gap:6px 8px;align-items:center;padding:6px 0;border-top:1px solid var(--line)}
.cec-key{flex:1 1 170px;font-weight:600}.cec-row select{flex:1 1 170px;width:auto}
.cec-row input.cec-src{flex:1 1 130px;width:auto}.cec-btns{white-space:nowrap}
.row>div,dd,dt{min-width:0}select,input{max-width:100%}table{table-layout:fixed}td{word-break:break-word}
td:last-child{width:auto;white-space:nowrap}header{flex-wrap:wrap}
@media(max-width:600px){.row{grid-template-columns:1fr}main{padding:12px}dl{grid-template-columns:1fr}
dt{margin-top:6px}dd{margin-bottom:2px}td:nth-child(2){display:none}}
main.wide{max-width:1280px}
table.mix-srcs td{padding:4px 4px;text-align:left;white-space:normal}table.mix-srcs td.mix-k{width:2em;color:var(--muted)}
.mix-top{display:flex;align-items:baseline;gap:14px}.mix-top h2{margin:0 0 8px;font-size:18px}
.mix-msg{flex:1;color:var(--bad);font-size:14px}.mix-setup{font-size:14px}
.mix-bus h3{margin:14px 0 6px;font-size:13px;text-transform:uppercase;letter-spacing:.6px;color:var(--muted)}
.mix-row{display:grid;grid-template-columns:repeat(5,1fr);gap:8px}
button.mix-src{margin:0;display:flex;flex-direction:column;align-items:flex-start;gap:2px;min-height:78px;
padding:8px 10px;background:#1a232d;border:2px solid var(--line);text-align:left;overflow:hidden}
.mix-n{font-size:12px;color:var(--muted)}.mix-label{font-size:16px;font-weight:600;word-break:break-word}
.mix-state{font-size:12px;color:var(--warn)}.mix-state.live{color:var(--muted)}
[data-row=program] button.mix-src.on{background:#5a1512;border-color:var(--bad)}
[data-row=preview] button.mix-src.on{background:#123a1d;border-color:var(--ok)}
button.mix-src.on .mix-n,button.mix-src.on .mix-state{color:#fff}
.mix-actions{display:flex;gap:12px;margin:18px 0 6px}.mix-actions button{margin:0;min-height:64px;min-width:140px;
font-size:20px;font-weight:700;letter-spacing:1px}button.mix-cut{background:#8e2c27}
button.mix-ovl{background:#2a3644}button.mix-ovl.on{background:var(--warn);color:#000}
.mix-behind{color:#f0a020;font-weight:600}button.mix-auto{background:#6b3a1e}button.mix-freeze{background:#2a3644}
button.mix-freeze.on{background:#e0c000;color:#000}button.mix-blank{background:#2a3644}button.mix-blank.on{background:#000;
border:2px solid var(--bad);color:var(--bad)}.mix-actions{flex-wrap:wrap}
@media(max-width:600px){table.mix-srcs td:nth-child(2){display:table-cell}.mix-actions button{flex:1}.mix-row{grid-template-columns:repeat(3,1fr)}}
"""

FAVICON = ('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32"><rect width="32" height="32" rx="7" '
           'fill="#141b23"/><rect x="5" y="8" width="22" height="14" rx="2" fill="none" stroke="#2bb3a3" '
           'stroke-width="2.5"/><path d="M12 26h8" stroke="#2bb3a3" stroke-width="2.5" stroke-linecap="round"/>'
           '<path d="M14 12l5 3-5 3z" fill="#2bb3a3"/></svg>')

JS = """
function store(k,v){try{if(v==null)sessionStorage.removeItem(k);else sessionStorage.setItem(k,v);}catch(e){}}
function stored(k){try{return sessionStorage.getItem(k);}catch(e){return null;}}
function showTab(t){var el=t&&!document.querySelector('nav.tabs a[data-tab="'+t+'"]')&&document.getElementById(t);
if(el&&el.closest('[data-pane]')){t=el.closest('[data-pane]').dataset.pane;setTimeout(function(){el.scrollIntoView();});}
if(!document.querySelector('nav.tabs a[data-tab="'+t+'"]'))t='overview';
document.querySelectorAll('nav.tabs a').forEach(function(a){a.classList.toggle('on',a.dataset.tab===t);});
document.querySelectorAll('[data-pane]').forEach(function(s){s.hidden=s.dataset.pane!==t;});store('tab',t);}
if(document.querySelector('nav.tabs')){showTab(location.hash.slice(1)||stored('tab')||'overview');
window.addEventListener('hashchange',function(){if(location.hash.length>1)showTab(location.hash.slice(1));});
document.querySelector('nav.tabs').addEventListener('click',function(e){var a=e.target.closest('a[data-tab]');
if(!a)return;e.preventDefault();showTab(a.dataset.tab);history.replaceState(null,'','#'+a.dataset.tab);});}
/* Settings sections stay open across a save (the page comes back from the redirect). */
document.querySelectorAll('details[id]').forEach(function(d){if(stored('open:'+d.id))d.open=true;
d.addEventListener('toggle',function(){store('open:'+d.id,d.open?'1':null);});});
function sync(){var s=document.getElementById('mode-static');if(!s)return;
document.getElementById('static-fields').style.display=s.checked?'block':'none';}
function codecs(){document.querySelectorAll('select[name=codec]').forEach(function(s){
s.form.querySelectorAll('.rtp-only').forEach(function(el){el.hidden=s.value!=='rtp';});
s.form.querySelectorAll('.srt-only').forEach(function(el){el.hidden=s.value!=='srt';});
s.form.querySelectorAll('.h264-only').forEach(function(el){el.hidden=s.value!=='rtp'&&s.value!=='srt';});
s.form.querySelectorAll('.ndi-only').forEach(function(el){el.hidden=s.value==='rtp'||s.value==='srt';});});}
document.addEventListener('change',function(e){if(e.target.name==='mode')sync();if(e.target.name==='codec')codecs();});
document.addEventListener('click',function(e){var b=e.target.closest('[data-stream]');if(!b)return;
var n=b.dataset.out,s=document.getElementById('stream-'+n);s.value=b.dataset.stream;
document.getElementById('source_ip-'+n).value=b.dataset.ip;
if(s.form.requestSubmit)s.form.requestSubmit();else s.form.submit();});
function poll(){fetch('/api/status',{credentials:'same-origin'}).then(function(r){return r.ok?r.json():null})
.then(function(d){if(!d)return;document.querySelectorAll('[data-k]').forEach(function(el){
var k=el.dataset.k;if(!(k in d))return;var v=d[k];el.textContent=v||'-';
if(/(state|\\.rec)$/.test(k))el.className='state'+(/ON AIR/.test(v||'')?' onair':/^(playing|sending|recording)/.test(v||'')?' playing':'');
if(k==='power')el.className=v==='OK'?'':'warn';});
var c=document.getElementById('countdown');if(c&&d.rollback!=null)c.textContent=d.rollback;}).catch(function(){});}
sync();codecs();if(document.querySelector('[data-k]'))setInterval(poll,3000);
/* Remote buttons (HDMI-CEC): Learn waits for the next button the player receives (out<n>.cec_seq). */
function cecRows(f){var x=f.querySelector('.cec-none');if(x)x.hidden=!!f.querySelector('.cec-row');}
function cecLearn(b){var row=b.closest('.cec-row'),f=b.closest('form'),n=f.dataset.cec,lab=row.querySelector('.cec-key'),
key=row.querySelector('input[name^=key_]'),t0=Date.now(),seq=null,old=lab.textContent;
function busy(on){f.querySelectorAll('[data-cec-learn]').forEach(function(x){x.disabled=on;});}
function done(t){lab.textContent=t;busy(false);}
busy(true);(function tick(){fetch('/api/status',{credentials:'same-origin'}).then(function(r){return r.ok?r.json():null})
.then(function(d){var s=d?d['out'+n+'.cec_seq']:null,k=d?d['out'+n+'.cec_key']:'';
if(seq!==null&&s!==seq&&k){var dup=false;f.querySelectorAll('input[name^=key_]').forEach(function(o){
if(o!==key&&o.value===k)dup=true;});if(dup){done(old);alert(d['out'+n+'.cec_name']+' is already mapped.');return;}
key.value=k;done(d['out'+n+'.cec_name']);return;}
if(seq===null)seq=s==null?'':s;var left=20-Math.floor((Date.now()-t0)/1000);
if(left<=0){done(key.value?old:'Nothing received (the TV may keep that button)');return;}
lab.textContent='Press a button on the remote\u2026 '+left;setTimeout(tick,400);}).catch(function(){done(old);});})();}
document.addEventListener('click',function(e){var b=e.target.closest('[data-cec-learn],[data-cec-remove],[data-cec-add]');
if(!b)return;var f=b.closest('form');if(b.hasAttribute('data-cec-learn'))return cecLearn(b);
if(b.hasAttribute('data-cec-remove')){b.closest('.cec-row').remove();return cecRows(f);}
var i=f.querySelectorAll('.cec-row').length;while(f.querySelector('[name=key_'+i+']'))i++;
var d=document.createElement('div');d.innerHTML=document.getElementById('cec-row-'+f.dataset.cec).innerHTML.replace(/__i__/g,i);
var row=d.firstChild;f.querySelector('.cec-rows').appendChild(row);cecRows(f);cecLearn(row.querySelector('[data-cec-learn]'));});
document.addEventListener('change',function(e){if(!e.target.matches('.cec-row select'))return;
e.target.closest('.cec-row').querySelectorAll('.cec-src').forEach(function(i){i.hidden=e.target.value!=='source';});});
/* Previews on view only (not on another tab, not an input's that is switched off). */
function thumbs(){document.querySelectorAll('img[data-thumb]').forEach(function(i){
if(document.hidden||!i.offsetParent)return;var n=new Image();n.onload=function(){i.src=n.src;i.classList.remove('none');};
n.onerror=function(){i.classList.add('none');};n.src='/thumb/'+i.dataset.thumb+'.jpg?'+Date.now();});}
setInterval(thumbs,2000);
/* An input's preview: per browser, off until switched on. */
function kept(k){try{return localStorage.getItem(k);}catch(e){return null;}}
function keep(k,v){try{if(v)localStorage.setItem(k,'1');else localStorage.removeItem(k);}catch(e){}}
document.querySelectorAll('input[data-preview]').forEach(function(c){var p=document.getElementById('pv-'+c.dataset.preview);
c.checked=!!kept('preview:'+c.dataset.preview);p.hidden=!c.checked;c.addEventListener('change',function(){
p.hidden=!c.checked;keep('preview:'+c.dataset.preview,c.checked);if(c.checked)thumbs();});});
document.querySelector('nav.tabs')&&document.querySelector('nav.tabs').addEventListener('click',function(){setTimeout(thumbs);});
document.addEventListener('submit',function(e){var m=e.target.dataset.confirm;if(m&&!confirm(m))e.preventDefault();});
var uf=document.getElementById('update-file');if(uf)uf.addEventListener('change',function(){
var f=uf.files[0],b=document.getElementById('update-button');b.disabled=true;if(!f)return;
var r=new FileReader();r.onload=function(){document.getElementById('update-data').value=r.result;b.disabled=false;};
r.readAsDataURL(f);});
var ul=document.getElementById('update-log');if(ul)setInterval(function(){fetch('/update/log',{credentials:'same-origin'})
.then(function(r){return r.ok?r.json():null}).then(function(d){if(!d)return;var end=ul.scrollTop+ul.clientHeight>=ul.scrollHeight-20;
ul.textContent=d.log;if(end)ul.scrollTop=ul.scrollHeight;var t={running:'Installing\u2026 do not switch the device off.',
failed:'The update failed; the previous version is still running. See the log.',done:'Installed. The device is rebooting.'};
var st=document.querySelector('[data-k=update_state]');if(st&&t[d.state])st.textContent=t[d.state];}).catch(function(){});},2000);
var rf=document.getElementById('restore-file');if(rf)rf.addEventListener('change',function(){
var f=rf.files[0],b=document.getElementById('restore-button');b.disabled=true;if(!f)return;
var r=new FileReader();r.onload=function(){document.getElementById('restore-data').value=r.result;b.disabled=false;};
r.readAsText(f);});
"""


def page(title, body, user=None, csrf=None, script="", wide=False):
    who = ""
    if user:
        who = ('<div class="who">%s &middot; <form class="inline" method="post" action="/logout">'
               '<input type="hidden" name="csrf" value="%s"><button class="small secondary">Log out</button>'
               '</form></div>' % (html.escape(user), csrf))
    # The device name in the tab title and header: with many units open, tabs are told apart.
    name = device_name()
    return ("<!doctype html><html lang=en><head><meta charset=utf-8>"
            "<meta name=viewport content='width=device-width,initial-scale=1'>"
            "<title>%s</title><link rel=icon href=/favicon.svg type='image/svg+xml'>"
            "<link rel=stylesheet href=/style.css></head><body>"
            "<header><h1>Pi<span>NDI</span> <small class=device>%s</small></h1>%s</header><main%s>%s</main>"
            "<script src=/app.js></script>%s</body></html>") % (
        html.escape("PiNDI · %s" % title if name.lower() == "pindi" else
                    "%s · %s" % (name, title) if title != "PiNDI" else "%s · PiNDI" % name),
        "" if name.lower() == "pindi" else html.escape(name), who, " class=wide" if wide else "", body,
        "<script src=%s></script>" % script if script else "")


def esc(v):
    return html.escape(str(v or ""), quote=True)


LOGIN_NEXT = ("/mixer",)  # pages a sign-in may return to (else the dashboard): nothing given by a link elsewhere


def login_page(error="", next_page=""):
    err = '<div class="msg err">%s</div>' % esc(error) if error else ""
    nxt = '<input type="hidden" name="next" value="%s">' % esc(next_page) if next_page in LOGIN_NEXT else ""
    body = ('<div class="login card"><h2>Sign in</h2>%s<form method="post" action="/login">%s'
            '<label>User</label><input type="text" name="user" autocomplete="username" autofocus required>'
            '<label>Password</label><input type="password" name="password" autocomplete="current-password" required>'
            '<button>Sign in</button></form>'
            '<p class="hint">%s &middot; serial %s</p></div>' % (err, nxt, esc(device_name()), esc(SERIAL)))
    return page("Sign in", body)


def certificate_html(hidden):
    """Device settings: the HTTPS certificate, how to check it, and uploading one's own."""
    c = cert_info()
    if not c:
        return ""
    back = ('<form class="inline" method="post" action="/tls/self" data-confirm="Go back to the device\'s own '
            'certificate?">%s<button class="secondary">Use the device\'s own certificate</button></form>' % hidden
            if not c["self"] else "")
    return (
        '<h2>HTTPS certificate</h2><dl><dt>Certificate</dt><dd>%s</dd><dt>For</dt><dd>%s</dd>'
        '<dt>Valid until</dt><dd>%s</dd><dt>SHA-256 fingerprint</dt><dd><code>%s</code></dd>'
        '<dt>Public-key pin</dt><dd><code>sha256//%s</code></dd></dl>'
        '<details class="more"><summary>More info</summary><p class="hint">%s To make sure a client talks to '
        'this device and not an impostor, compare the fingerprint with what the browser shows, or pin the key: '
        '<code>curl --pinnedpubkey sha256//%s -k https://...</code> (the connection is refused if the key differs, '
        'even with <code>-k</code>).</p></details>'
        '<details class="cfg" id="tls-own"><summary>Install your own certificate</summary>'
        '<form method="post" action="/tls">%s<div class="row"><div><label>Your own certificate (PEM, with any '
        'intermediate certificates)</label><textarea name="cert" rows="4" placeholder="-----BEGIN CERTIFICATE-----"'
        '></textarea></div><div><label>Its private key (PEM, not password-protected)</label><textarea name="key" '
        'rows="4" placeholder="-----BEGIN PRIVATE KEY-----"></textarea></div></div><p class="hint">From your '
        'organisation\'s certificate authority, for this device\'s name or address: browsers that trust that '
        'authority then show no warning.</p><button class="secondary">Install certificate</button></form></details>'
        '%s' %
        ("Uploaded" if not c["self"] else "This device's own (self-signed); made again when its name or address "
         "changes", esc(", ".join(c["names"]) or "-"), esc(c["until"]), esc(c["fingerprint"]), esc(c["pin"]),
         "Browsers warn about a self-signed certificate until it is accepted." if c["self"] else "",
         esc(c["pin"]), hidden, back))


def dashboard(session):
    csrf = session["csrf"]
    hidden = '<input type="hidden" name="csrf" value="%s">' % csrf
    parts = []

    flash = session.pop("flash", None)
    session["flash"] = None
    if flash:
        parts.append('<div class="msg %s">%s</div>' % (flash[0], esc(flash[1])))

    if session.get("net") is not None:  # the broker's pending network change
        parts.append(
            '<div class="msg warn"><b>New network settings are active.</b> They will be undone in '
            '<span id="countdown">%d</span> s unless you keep them.<form method="post" action="/network/confirm">'
            '%s<button>Keep these settings</button> <button class="secondary" formaction="/network/revert">'
            'Undo now</button></form></div>' % (session["net"], hidden))

    net = live_network()
    outs = outputs()
    ins = inputs()

    def options(choices, current):
        return "".join('<option value="%s"%s>%s</option>' % (esc(v), " selected" if v == current else "", label)
                       for v, label in choices)

    def more(text):
        """Longer help, folded away until asked for."""
        return '<details class="more"><summary>More info</summary><p class="hint">%s</p></details>' % text

    # Tabs: each card says which one it is on (data-pane); without JavaScript they are all shown.
    tabs = [("overview", "Overview"), ("outputs", "Outputs"), ("inputs", "Inputs"), ("mixer", "Mixer"),
            ("settings", "Settings"), ("system", "System")]
    parts.append('<nav class="tabs">%s</nav>' % "".join(
        '<a href="#%s" data-tab="%s">%s</a>' % (t, t, label) for t, label in tabs))

    # Device
    hl, hw = health()
    ndi = ndi_info()
    ndi_text = "SDK %s &middot; Full NDI (SpeedHQ) receive and send" % esc(ndi["version"] or "?")
    if ndi["hx_receive"]:
        ndi_text += " &middot; NDI|HX receive available"
    else:
        ndi_text += ('<span class="hint block">NDI|HX: not available &ndash; the standard NDI SDK has no HX '
                     'decoder or encoder (that needs the NDI Advanced SDK and a vendor licence from NDI). '
                     'Software HX senders automatically send Full NDI to this device instead; cameras that '
                     'only send HX will not show a picture.</span>')
    rows = [
        ("IP address", '<span data-k="ip">%s</span>' % esc(net["address"] or "-")),
        ("Network traffic", '<span data-k="net">%s</span>' % esc(TRAFFIC.text()) + more(
            'Everything this device receives and sends on the network (wired and Wi-Fi). A Full NDI 1080p60 stream '
            'takes up to about 130 Mbit/s, depending on the picture (still images far less).')),
        ("Health", '<span data-k="health">%s</span>' % esc(hl)),
        ("Power / cooling", '<span data-k="power" class="%s">%s</span>' % ("" if hw == "OK" else "warn", esc(hw))),
        ("Software", "PiNDI %s" % esc(version())),
    ]
    details = ([("Wi-Fi", wifi_state_text())] if wifi_enabled() else []) + [
        ("NDI", ndi_text),
        ("Device name", "%s <span class=\"hint\">(NDI sources from this device: %s (&hellip;))</span>" %
         (esc(device_name()), esc(ndi_host_name()))),
        ("Serial", esc(SERIAL)),
        ("Model", esc(MODEL)),
        ("OS updates", os_update_text()),
        ("Clock", clock_text()),
        ("Outputs", "%d display output%s" % (len(outs), "" if len(outs) == 1 else "s")),
        ("Inputs", "%d capture device%s" % (len(ins), "" if len(ins) == 1 else "s")),
    ]
    parts.append('<section class="card" data-pane="overview"><h2>Device</h2><dl>%s</dl>'
                 '<details class="cfg" id="device-more"><summary>More details</summary><dl>%s</dl></details>'
                 '</section>' % ("".join("<dt>%s</dt><dd>%s</dd>" % r for r in rows),
                                 "".join("<dt>%s</dt><dd>%s</dd>" % r for r in details)))

    # At a glance: what each output shows and each input sends (their cards are on their own tabs)
    glance = ['<tr><td>Output %d &middot; %s</td><td data-k="out%d.source">%s</td><td><span data-k="out%d.state" '
              'class="state%s">%s</span></td></tr>' %
              (o["n"], esc(o["connector"]), o["n"], esc(o["source"] or "-"), o["n"],
               " playing" if o["state"].startswith("playing") else "", esc(o["state"]))
              if o["enabled"] else '<tr><td>Output %d &middot; %s</td><td>-</td><td>disabled</td></tr>' %
              (o["n"], esc(o["connector"])) for o in outs]
    glance += ['<tr><td>%s</td><td>%s</td><td><span data-k="in%d.state" class="state%s">%s</span></td></tr>' %
               (esc(i["label"]), esc(i["name"] or default_in_stream(i["slot"])) if i["slot"] else "-", i["slot"] or 0,
                " onair" if "ON AIR" in i["state"] else " playing" if i["state"].startswith("sending") else "",
                esc(i["state"] or ("starting" if i["enabled"] else "off")))
               for i in ins]
    rec = recording()
    if rec["encoder"] and (rec["drive"] or rec["inputs"]):
        glance.append('<tr><td>Recording</td><td data-k="rec.drive">%s</td><td><span data-k="rec.state" '
                      'class="state">%s</span></td></tr>' % (esc(rec["drive_text"]), esc(rec["state"])))
    if glance:
        parts.append('<section class="card" data-pane="overview"><h2>Outputs and inputs</h2><table>%s</table>'
                     '</section>' % "".join(glance))

    def cec_row(i, k, list_id):
        """One button mapping of the remote's editor (k None: the template for a new one)."""
        action = k["action"] if k else "next"
        hide = "" if action == "source" else " hidden"
        return ('<div class="cec-row"><input type="hidden" name="key_%s" value="%s"><span class="cec-key">%s</span>'
                '<select name="action_%s" aria-label="Action">%s</select>'
                '<input type="text" class="cec-src" name="stream_%s" value="%s" list="%s" placeholder="Stream name" '
                'maxlength="159" aria-label="Stream"%s>'
                '<input type="text" class="cec-src" name="ip_%s" value="%s" placeholder="Any IP" maxlength="15" '
                'aria-label="Source IP"%s><span class="cec-btns"><button type="button" class="small secondary" '
                'data-cec-learn>Learn</button> <button type="button" class="small secondary" data-cec-remove>'
                'Remove</button></span></div>' % (
                    i, "%02x" % k["code"] if k else "", esc(cec_key_name(k["code"])) if k else "No button yet",
                    i, options(CEC_ACTIONS, action), i, esc(k["stream"] if k else ""), list_id, hide,
                    i, esc(k["ip"] if k else ""), hide))

    def cec_editor(o):
        """The remote's button mappings and channel list (only once the remote control is on)."""
        n = o["n"]
        if not (o["cec_remote"] and o["enabled"]):
            return ""
        cfg = cec_cfg.get(n, {"keys": [], "channels": []})
        list_id = "cec-src-%d" % n
        channels = "\n".join(c["stream"] + (" @ " + c["ip"] if c["ip"] else "") for c in cfg["channels"])
        return (
            '<details class="cfg" id="out%d-cec"><summary>Remote buttons (experimental)</summary>'
            '<p class="status">Remote control: <span data-k="out%d.cec">%s</span></p>'
            '<form method="post" action="/cec-remote" data-cec="%d">%s<input type="hidden" name="n" value="%d">'
            '<div class="cec-rows">%s</div><p class="hint cec-none"%s>No buttons mapped yet.</p>'
            '<button type="button" class="secondary" data-cec-add>Add mapping</button>'
            '<label>Channel list for Next / Previous (optional)</label>'
            '<textarea name="channels" rows="4" placeholder="Empty: the NDI sources on the network, A&ndash;Z">%s'
            '</textarea><p class="hint">One source per line, in order: an NDI stream name, optionally followed by '
            '<code> @ &lt;source IP&gt;</code>, or an <code>rtp://</code> or <code>srt://</code> address.</p>%s'
            '<button>Save remote buttons</button></form><datalist id="%s">%s</datalist>'
            '<template id="cec-row-%d">%s</template></details>' % (
                n, n, esc(cec_status(n)["text"]), n, hidden, n,
                "".join(cec_row(i, k, list_id) for i, k in enumerate(cfg["keys"])),
                " hidden" if cfg["keys"] else "", esc(channels),
                more('Add mapping waits 20 seconds for a button on the TV remote, then you choose what it does. '
                     'A button that never shows up is one the TV keeps for itself (often channel and volume). '
                     'Blank and Splash screen hold the picture back and silence the sound; press the button '
                     'again, or any source button, to get the picture back. Saved source goes back to the '
                     'stream in the settings above. Choices made with the remote last until the player '
                     'restarts: then the saved source plays again. Saving here restarts nothing.'),
                list_id, "".join('<option value="%s">%s</option>' % (esc(x["stream"]), esc(x["name"]))
                                 for x in cec_srcs),
                n, cec_row("__i__", None, list_id)))

    def remote_box(o):
        """Output settings: the remote control's opt-in (off by default; saving it restarts the player)."""
        return ('<h3 class="group">Remote control</h3><label class="check"><input type="checkbox" name="cec_remote" '
                'value="1"%s> Use the TV remote&#39;s buttons (HDMI-CEC) <span class="badge">experimental</span>'
                '</label>%s' % (" checked" if o["cec_remote"] else "", more(
                    'The TV passes some of its remote&#39;s buttons on, over HDMI-CEC, to the device on the input '
                    'it shows (HDMI-CEC must be on in the TV&#39;s settings: Anynet+, SimpLink, Bravia Sync, ...). '
                    'Which ones is up to the TV: usually the arrows, OK, the numbers, the colour and play buttons; '
                    'rarely channel and volume. With this on, PiNDI tells the TV it is the source to show, so the '
                    'TV may switch to its input. Map the buttons under Remote buttons once saved.')))

    any_remote = any(o["cec_remote"] and o["enabled"] for o in outs)
    cec_cfg = read_cec_remote() if any_remote else {}
    cec_srcs = visible_sources() if any_remote else []

    def overlay_box(o):
        """Output settings: the overlay, a second NDI stream with transparency over the video."""
        n = o["n"]
        return ('<h3 class="group">Overlay</h3><div class="row"><div><label>Overlay stream (optional)</label>'
                '<input type="text" name="overlay" value="%s" placeholder="None" maxlength="159" list="ov-src-%d">'
                '</div><div><label>Overlay source IP</label><input type="text" name="overlay_ip" value="%s" '
                'placeholder="Any" maxlength="15"></div></div><datalist id="ov-src-%d">%s</datalist>%s' % (
                    esc(o["overlay"]), n, esc(o["overlay_ip"]), n,
                    "".join('<option value="%s">%s</option>' % (esc(x["stream"]), esc(x["name"]))
                            for x in ov_srcs),
                    more('Graphics with transparency over the video: lower thirds, a logo, a score, from a sender '
                         'that gives its picture an alpha channel (CasparCG, vMix, OBS with the NDI plugin, '
                         'Resolume, NDI Tools). The sender says how transparent each pixel is: this is not a '
                         'chroma key, and a stream without an alpha channel is not shown. The display blends it, '
                         'so it costs no time on the picture, but receiving it costs as much as a second stream '
                         '(at 1080p60 that is a lot for a Pi 3 or 4: send graphics at 30 fps or less). It shows '
                         'over the video only, not over the splash, and keeps its own aspect ratio, full screen. '
                         'The sound is the main stream&#39;s. NDI only.')))
    ov_srcs = visible_sources()
    mix_cfg = mixer_config()
    mix_roles = {n: r for n, r in mix_cfg["roles"].items() if r} if mix_cfg["on"] else {}
    mix_names = dict(MIXER_ROLES)

    def mix_note(n):
        """An output with a mixer role: what it shows instead of its own stream."""
        if n not in mix_roles:
            return ""
        return ('<p class="msg warn">Mixer mode: this output shows the %s (<a href="/mixer">open the mixer</a>, '
                '<a href="#mixer">set up</a>). Its own stream settings below are not used.</p>' %
                esc(mix_names[mix_roles[n]].split(": ")[1]))

    # One card per display output
    if not outs:
        parts.append('<section class="card" data-pane="outputs"><h2>Outputs</h2><p class="hint">No display outputs '
                     'reported - is the player running?</p></section>')
    for o in outs:
        n = o["n"]
        link = "disabled" if not o["enabled"] else (o["link"] + (" " + o["mode"] if o["mode"] else ""))
        badge = '<span class="badge%s">%s</span>' % (" on" if o["link"] == "connected" and o["enabled"] else "",
                                                     esc(link))
        k = "out%d." % n
        status_rows = "" if not o["enabled"] else (
            '<div class="preview"><img class="thumb" data-thumb="%d" alt="What output %d shows now" '
            'src="/thumb/%d.jpg"></div>' % (n, n, n) +
            '<dl><dt>State</dt><dd><span data-k="%sstate" class="state%s">%s</span></dd>'
            '<dt>Looking for</dt><dd data-k="%starget">%s</dd>'
            '<dt>Connected to</dt><dd data-k="%ssource">%s</dd>'
            '<dt>Source</dt><dd data-k="%svideo">%s</dd>'
            '<dt>Output</dt><dd data-k="%sshown">%s</dd>'
            '<dt>Format</dt><dd data-k="%sformat">%s</dd>'
            '<dt>Audio</dt><dd data-k="%saudio">%s</dd>'
            '<dt>Latency</dt><dd><span data-k="%slatency">%s</span>%s</dd>%s</dl>' %
            (k, " playing" if o["state"].startswith("playing") else "", esc(o["state"]), k, esc(o["target"]),
             k, esc(o["source"] or "-"), k, esc(o["video"] or "-"), k, esc(o["shown"] or "-"),
             k, esc(o["format"] or "-"),
             k, esc(o["audio"] or "-"),
             k, esc(o["latency"] or "-"),
             more('Measured per frame: from the moment the sender handed it to NDI until it was on screen. Not '
                  'included: the camera/capture before the sender and the monitor&#39;s own processing.'),
             '<dt>Overlay</dt><dd data-k="%soverlay">%s</dd>' % (k, esc(o["overlay_state"] or "-"))
             if o["overlay"] else ""))
        parts.append(
            '<section class="card" id="out%d" data-pane="outputs"><h2>Output %d &middot; %s %s</h2>%s'
            '<details class="cfg" id="out%d-cfg"><summary>Settings</summary>'
            '<form method="post" action="/output">%s<input type="hidden" name="n" value="%d">'
            '<label class="check"><input type="checkbox" name="enabled" value="1"%s> Enabled '
            '<span class="hint">(off: no NDI is received and this HDMI port is switched off)</span></label>'
            '<h3 class="group">Source</h3><div class="row">'
            '<div><label>Stream name</label><input type="text" id="stream-%d" name="stream" '
            'value="%s" placeholder="%s" maxlength="159"></div><div><label>Source IP</label>'
            '<input type="text" id="source_ip-%d" name="source_ip" value="%s" placeholder="Any" maxlength="15">'
            '</div><div><label>Backup stream (optional)</label><input type="text" name="backup" value="%s" '
            'placeholder="None" maxlength="200"></div>'
            '<div><label>Receive quality</label><select name="bandwidth">%s</select></div>'
            '<div><label>From other PiNDIs</label><select name="via">%s</select></div></div>'
            '<label class="check"><input type="checkbox" name="low_delay" value="1"%s> Lowest delay '
            '<span class="hint">(lip sync: always Full NDI, fast frame pacing)</span></label>'
            '<p class="hint">Empty stream name = %s, empty IP = any host.</p>%s%s'
            '<h3 class="group">Picture</h3><div class="row">'
            '<div><label>Display mode</label><select name="display_mode">%s</select></div>'
            '<div><label>Rotation</label><select name="rotate">%s</select></div>'
            '<div><label>Mirror</label><select name="mirror">%s</select></div>'
            '<div><label>Brightness</label><select name="brightness">%s</select></div>'
            '<div><label>Frame pacing</label><select name="pacing">%s</select></div>'
            '<div><label>Display off without video</label><select name="standby">%s</select>'
            '<label class="check"><input type="checkbox" name="cec" value="1"%s> Also switch the TV off '
            'and on (HDMI-CEC)</label></div></div>%s'
            '<h3 class="group">Sound</h3><div class="row">'
            '<div><label>Audio output</label><select name="audio">%s</select></div>'
            '<div><label>Audio delay (ms)</label><input type="number" name="audio_delay" min="20" max="1000" '
            'step="10" value="%s"></div></div>%s%s'
            '<button>Save output %d</button> '
            '<button class="secondary" formaction="/identify" name="identify" value="1">Identify</button> '
            '<button class="secondary" name="reset" value="1">Reset to default</button></form></details>%s</section>' %
            (n, n, esc(o["connector"]), badge, mix_note(n) + status_rows, n, hidden, n,
             " checked" if o["enabled"] else "",
             n, esc(o["stream"]), esc(default_out_stream(n)), n, esc(o["source_ip"]), esc(o["backup"]),
             options(BANDWIDTHS, o["bandwidth"]), options(VIAS, o["via"]), " checked" if o["low_delay"] else "",
             esc(default_out_stream(n)),
             more('A source IP is also searched directly, so senders on other subnets work. The backup plays '
                  'while the main stream is unavailable. The low-bandwidth preview is a small (typically '
                  '640&times;360) stream every sender provides, for slow networks. From other PiNDIs: '
                  'Automatic takes the H.264 over SRT a PiNDI sender offers instead of its NDI (a few Mbit/s '
                  'instead of 100 or more, decoded in hardware) where this device has the hardware decoder '
                  '(Pi 3 or 4), and goes back to NDI by itself when that fails; NDI only never does; H.264 over '
                  'SRT only shows nothing from a sender that doesn&#39;t offer it. Lowest delay: '
                  'for screens and projectors where the picture must keep up with the live sound (lip sync), '
                  'whatever is set for those two and for frame pacing. Also put the projector or TV in its game '
                  'or low-latency mode, and send 60 fps from the camera. '
                  'An H.264 RTP stream instead of '
                  'NDI: <code>rtp://&lt;multicast group&gt;:&lt;port&gt;</code>, or <code>rtp://:&lt;port&gt;</code> '
                  'for one sent to this device. An SRT stream: <code>srt://&lt;sender&gt;:&lt;port&gt;</code> calls '
                  'the sender (another PiNDI, OBS, ffmpeg, an encoder), <code>srt://:&lt;port&gt;</code> waits for '
                  'it to call; add <code>?passphrase=...</code> if it is encrypted, '
                  '<code>&amp;latency=&lt;ms&gt;</code> for a slow network. Backup and receive quality are for '
                  'NDI only.'), overlay_box(o),
             options(mode_choices(o), o["mode_setting"]),
             options(ROTATIONS, o["rotate"]), options(MIRRORS, o["mirror"]),
             options(BRIGHTNESSES, o["brightness"]), options(PACINGS, o["pacing"]),
             options(STANDBYS, o["standby"]), " checked" if o["cec"] else "",
             more('180&deg; is for ceiling mounting, mirror for rear projection. With the display switched off '
                  'the monitor goes to sleep; it comes back on as soon as the stream appears. Brightness lightens '
                  'or darkens the mid-tones; black and white stay as they are. Smooth frame pacing shows every '
                  'frame for the same number of refreshes, timed by when the sender captured it, so motion does '
                  'not judder (experimental: it can drop frames on a Pi 3).'),
             options(audio_choices(), o["audio_out"]), esc(o["audio_delay"]),
             more('The delay is the least used; it is raised automatically when a sender&#39;s audio arrives '
                  'unevenly. The picture appears about 25 ms after it arrives.'), remote_box(o), n, cec_editor(o)))

    # NDI sources on the network
    srcs = visible_sources()
    enabled_outs = [o["n"] for o in outs if o["enabled"]]
    if srcs and enabled_outs:
        def use_buttons(s):
            return " ".join(
                '<button type="button" class="small secondary" data-out="%d" data-stream="%s" data-ip="%s">'
                'Use%s</button>' % (n, esc(s["stream"]), esc(s["ip"]), " for %d" % n if len(outs) > 1 else "")
                for n in enabled_outs)
        parts.append('<details class="card" id="sources" data-pane="outputs"><summary><h2>NDI sources on the network '
                     '<span class="badge">%d</span></h2></summary><table>%s</table></details>' %
                     (len(srcs), "".join('<tr><td>%s</td><td>%s</td><td>%s</td></tr>' %
                                         (esc(s["name"]), esc(s["ip"]), use_buttons(s)) for s in srcs)))

    parts.append(mixer_settings_html(hidden, outs, srcs))

    # Outgoing streams (capture devices)
    used = {i["slot"] for i in ins if i["slot"]}
    free_slots = [n for n in range(1, 9) if n not in used]
    hx_ok, rtp_ok, srt_ok = hx_send_available(), h264_encoder(), srt_available()
    my_ip = live_network()["address"]

    def codec_field(i):
        """Codec choice, only where H.264 can be sent (else Full NDI, nothing to choose)."""
        if not rtp_ok:
            return ""
        codec = i.get("codec", "speedhq")
        choices = [c for c in CODECS if (c[0] != "hx" or hx_ok or codec == "hx") and
                   (c[0] != "srt" or srt_ok or codec == "srt")]
        hint, warn = "", ""
        if hx_ok:
            hint = ('NDI|HX: H.264 from the Pi&#39;s hardware encoder &ndash; far less CPU and bandwidth; receivers '
                    'need NDI|HX support (NDI Tools, vMix, OBS...). ')
            if ndi_evaluation():
                warn = ('Without an NDI Advanced SDK licence (Settings) the video of an NDI|HX stream stops after '
                        '30 minutes; the sound goes on.')
        hint += ('H.264 RTP: the same hardware H.264, as a standard RTP stream instead of NDI &ndash; no licence, '
                 'low delay, a few Mbit/s, for a wired local network. H.264 SRT: the same over SRT, which sends '
                 'lost packets again &ndash; for Wi-Fi, other networks and the internet, optionally encrypted. '
                 'Neither is found by NDI discovery: see the address below.')
        if not srt_ok:
            warn += (' SRT needs libsrt: run install.sh on this device with internet access.')
        return ('<div><label>Codec</label><select name="codec">%s</select>%s%s</div>'
                '<div class="rtp-only"><label>RTP destination</label><input type="text" name="rtp_dest" value="%s" '
                'placeholder="e.g. 239.255.0.1:5004" maxlength="21"><span class="hint block">A multicast group or '
                'one receiver&#39;s address.</span>%s</div>'
                '<div class="srt-only"><label>SRT address</label><input type="text" name="srt_url" value="%s" '
                'placeholder="srt://:9000" maxlength="255"><span class="hint block"><code>srt://:9000</code> to '
                'wait for receivers, <code>srt://&lt;receiver&gt;:9000</code> to call one.</span>%s</div>'
                '<div class="h264-only"><label>Bit rate (kbit/s)</label><input type="number" name="kbps" '
                'min="500" max="25000" step="100" value="%s" placeholder="Automatic"><span class="hint block">'
                'Automatic: about 6 Mbit/s at 1080p30.</span></div>%s' %
                (options(choices, codec), '<span class="hint block warn">%s</span>' % warn.strip() if warn else "",
                 more(hint), esc(i.get("rtp_dest", "")),
                 more('A multicast group (239.x.x.x:port) that any number of receivers join, or one receiver&#39;s '
                      'address. Another PiNDI shows it with the stream <code>rtp://239.255.0.1:5004</code> '
                      '(<code>rtp://:5004</code> when sent to its own address). Audio goes to port + 2.'),
                 esc(i.get("srt_url", "")),
                 more('<code>srt://:9000</code>: receivers call this device on port 9000 (up to 8; another PiNDI '
                      'shows it with the stream <code>srt://%s:9000</code>, VLC opens the same address). '
                      '<code>srt://&lt;receiver&gt;:9000</code>: this device calls that receiver. Add '
                      '<code>?passphrase=&lt;10-79 characters&gt;</code> to encrypt, <code>&amp;latency=&lt;ms&gt;'
                      '</code> for a slow or far network (default 120).' %
                      (esc(my_ip) if my_ip else "&lt;this device&gt;")),
                 esc(i.get("kbps", "")), offer_field(i)))

    def offer_field(i):
        """An NDI input's offer of H.264 over SRT to PiNDI decoders (needs libsrt, as the encoder above)."""
        if not srt_ok:
            return ""
        return ('<div class="ndi-only"><label class="check"><input type="checkbox" name="offer_srt" value="1"%s> '
                'Offer H.264 over SRT to PiNDI decoders</label>%s</div>' %
                (" checked" if i.get("offer_srt", True) else "",
                 more('Other PiNDIs showing this stream take it as H.264 over SRT instead of NDI, by themselves: '
                      'a few Mbit/s each instead of 100 or more, decoded in hardware (a Pi 3 or 4 decoder). '
                      'Other NDI receivers (OBS, vMix...) see no difference. The H.264 is only encoded while a '
                      'PiNDI takes it (up to 8 at once; more get NDI), on port %d, at about 6 Mbit/s for 1080p30.' %
                      (9100 + (i.get("slot") or 1)))))

    def watch_line(i):
        """Where receivers find an RTP or SRT input (NDI ones are found by name): the address to open."""
        if not (i["enabled"] and i["slot"]) or i.get("codec") not in ("rtp", "srt"):
            return ""
        links = []
        if i["codec"] == "rtp":
            m = re.match(r"^(\d+)\.[\d.]+:(\d+)$", i.get("rtp_dest", ""))
            if i.get("sdp"):
                links.append('<a href="/in%d.sdp">SDP file</a> for VLC, ffmpeg or OBS' % i["slot"])
            if m:
                multicast = 224 <= int(m.group(1)) <= 239
                url = "rtp://%s" % i["rtp_dest"] if multicast else "rtp://:%s" % m.group(2)
                links.append("another PiNDI: <code>%s</code>%s" % (
                    esc(url), "" if multicast else " on %s" % esc(i["rtp_dest"].rsplit(":", 1)[0])))
        else:
            try:
                u = srt_url(i.get("srt_url", ""))
            except ValueError:
                u = None
            if not u or not u["listen"]:
                return ""  # it calls the receiver, which listens: nothing to open
            url = "srt://%s:%d" % (my_ip, u["port"]) if my_ip else ""
            if url and u["streamid"]:
                url += "?streamid=" + urllib.parse.quote(u["streamid"], safe="")
            links.append("%s in VLC, ffmpeg, OBS or another PiNDI%s" % (
                '<a href="%s">%s</a>' % (esc(url), esc(url)) if url else
                "<code>srt://&lt;this device&gt;:%d</code>" % u["port"],
                " (encrypted: give the receiver the passphrase)" if u["passphrase"] else ""))
        return "<p>Watch it: %s</p>" % " &middot; ".join(links) if links else ""

    cards = []
    for i in ins:
        slot = i["slot"] or (free_slots.pop(0) if free_slots else 0)
        cap_choices = [("", "Automatic (best up to 1080p30)")] + i["modes"]
        if i["mode"] and i["mode"] not in dict(i["modes"]):
            cap_choices.append((i["mode"], i["mode"]))
        state = i["state"] or ("starting" if i["enabled"] else "off")
        live = ""
        if i["enabled"] and i["live_mode"] and state.startswith("ready"):
            live = " &middot; %s &middot; camera delivers %s fps" % (esc(i["live_mode"]), esc(i["cam_fps"] or "0"))
        elif i["enabled"] and i["live_mode"]:
            live = " &middot; %s &middot; %s fps sent" % (esc(i["live_mode"]), esc(i["fps"]))
            if i["cam_fps"]:
                live += " (camera delivers %s fps" % esc(i["cam_fps"])
                if i["damaged"] not in ("", "0"):
                    live += ", %s damaged frame%s skipped in the last 2 s" % (
                        esc(i["damaged"]), "" if i["damaged"] == "1" else "s")
                live += ")"
        if i["audio"]:
            live += " &middot; audio: %s" % esc(i["audio"])
        if i["picture"]:
            live += " &middot; %s" % esc(i["picture"])
        k = "in%d." % slot
        remove = ('<button class="secondary" name="remove" value="1">Forget this device</button>'
                  if not i["present"] else "")
        picture = ('<div><label>Picture</label><p class="hint">Whatever the HDMI source sends (shown in the '
                   'status).</p>%s</div>' % more('The source is offered only the modes this connector&#39;s CSI-2 '
                                                 'lanes can carry: up to 1080p60 with 4 lanes, 1080p30 with 2.'))
        timing = more('%s audio clock runs a little fast or slow, which receivers eventually catch up on by '
                      'dropping audio. In step with this Pi&#39;s clock avoids that.' %
                      ("The bridge&#39;s (the HDMI source&#39;s)" if i.get("csi") else "A capture card&#39;s"))
        deflicker = ('<div><label>Deflicker</label><select name="deflicker">%s</select>%s</div>'
                     '<div><label>Deflicker strength</label><select name="deflicker_strength">%s</select></div>' %
                     (options(DEFLICKERS, i["deflicker"]),
                      more('Evens out flicker from LED lights (Christmas lights, LED stage and house lights) in the '
                           'picture this device sends: each part of the picture is held to its own recent '
                           'brightness. <b>Fast flicker</b> averages over a quarter of a second, <b>Slow strobe</b> '
                           'over one and a half, <b>Very slow strobe</b> over three: choose one longer than a '
                           'pulse. <b>Normal</b> strength evens out mild flicker and lets any bigger change '
                           'through at once. <b>Strong</b> also flattens deep flicker, such as small lights '
                           'that nearly go out between flashes; a real change gets through after about 0.15 s. '
                           '<b>Maximum</b> corrects even more, but real changes of up to three quarters take up '
                           'to the whole averaging time to come through. Slow or partial changes may lag: best '
                           'on cameras that don&#39;t move. It can&#39;t remove dark bands that roll through the '
                           'picture, and costs CPU (on a Pi 3, fewer frames). The status shows how much it '
                           'evens out.'),
                      options(DEFLICKER_STRENGTHS, i["deflicker_strength"])))
        camera = (
            '<div><label>Anti-flicker (USB cameras)</label><select name="antiflicker">%s</select></div>'
            '<div><label>Shutter (USB cameras)</label><select name="shutter">%s</select>%s</div>' %
            (options(ANTIFLICKERS, i["antiflicker"]), options(SHUTTERS, i["shutter"]),
             more('For webcams and USB PTZ cameras: the camera&#39;s own cure for flicker from LED lights, set at '
                  'every start. <b>Anti-flicker</b> keeps automatic exposure to flicker-free times. A fixed '
                  '<b>shutter</b> is surer: 1/60 s takes in whole flicker cycles of lights on 60 Hz power, 1/120 s '
                  'too for most LEDs but not cheap ones that flicker at 60 Hz (use 1/60 or 1/30 s). A shutter '
                  'longer than a frame (1/30 s at 60 fps) can lower the frame rate, and with a fixed shutter the '
                  'camera no longer adjusts to the light. HDMI capture cards have none of this: set the camera '
                  'itself. The status shows what the camera took. The camera&#39;s own setting leaves it as it '
                  'is (e.g. as set in a PTZ camera&#39;s menu).')))
        if i.get("csi") and i["csi"] == csi_audio(read_env()):  # the HDMI source sets the mode; sound over I2S
            fields = ('%s%s<div><label>Audio</label><select name="audio">%s</select><span class="hint block">48 kHz '
                      'stereo (the source is offered nothing else).</span></div>'
                      '<div><label>Audio timing</label><select name="audio_sync">%s</select>%s</div>%s' %
                      (picture, codec_field(i), options([("auto", "From the bridge (I2S)"), ("off", "Off")],
                                                        i["audio_setting"]),
                       options(AUDIO_SYNCS, i["audio_sync"]), timing, deflicker))
        elif i.get("csi"):  # the bridge's sound isn't wired to the Pi
            fields = ('%s%s<div><label>Audio</label><p class="hint">None: wire the bridge&#39;s audio to the Pi and '
                      'choose it under Camera connectors, HDMI audio (I2S).</p>'
                      '<input type="hidden" name="audio" value="off"></div>%s' % (picture, codec_field(i), deflicker))
        else:
            fields = (
                '<div><label>Capture mode</label><select name="mode">%s</select></div>%s'
                '<div><label>Audio</label><select name="audio">%s</select></div>'
                '<div><label>Audio timing</label><select name="audio_sync">%s</select>%s</div>'
                '<div><label>Picture levels</label><select name="range">%s</select><span class="hint block">Change '
                'only if shadows look grey and washed out.</span></div>%s%s' %
                (options(cap_choices, i["mode"]), codec_field(i),
                 options([("auto", "From the device (USB audio)"), ("off", "Off")], i["audio_setting"]),
                 options(AUDIO_SYNCS, i["audio_sync"]), timing, options(RANGES, i["range"]), deflicker, camera))
        preview = ""
        if i["slot"] and i["enabled"] and i["present"]:  # made by the sender, which runs the enabled inputs only
            preview = ('<div class="preview" id="pv-in%d" hidden><img class="thumb none" data-thumb="in%d" '
                       'alt="What input %d captures now"></div>' % (slot, slot, slot))
        cards.append(
            '<section class="card" data-pane="inputs">%s<h2>%s <span class="badge%s">%s</span></h2>'
            '<p class="status">Status: <span data-k="%sstate" class="state%s">%s</span>%s</p>%s%s'
            '<details class="cfg" id="in-%s"><summary>Settings</summary>'
            '<p class="hint">Device: <code>%s</code></p>'
            '<form method="post" action="/outgoing">%s<input type="hidden" name="device" value="%s">'
            '<input type="hidden" name="slot" value="%d">'
            '<label class="check"><input type="checkbox" name="enabled" value="1"%s> Send this input</label>'
            '<div class="row"><div><label>Stream name</label><input type="text" name="name" value="%s" '
            'placeholder="%s" maxlength="100"></div>%s</div>'
            '<button>Save</button> %s</form></details></section>' %
            (preview, esc(i["label"]), " on" if i["present"] else "", "connected" if i["present"] else "not connected",
             k, " onair" if "ON AIR" in state else " playing" if state.startswith("sending") else "",
             esc(state), live, watch_line(i),
             '<label class="check"><input type="checkbox" data-preview="in%d"> Preview <span class="hint">(a still '
             'every 2 s while this page is open)</span></label>' % slot if preview else "",
             esc(re.sub(r"\W+", "-", i["id"]).strip("-")), esc(i["id"]), hidden,
             esc(i["id"]), slot, " checked" if i["enabled"] else "", esc(i["name"]), esc(default_in_stream(slot)),
             fields, remove))
    if not cards:
        cards.append('<section class="card" data-pane="inputs"><h2>Inputs</h2><p class="hint">No capture devices '
                     'detected. Plug in a USB HDMI capture card and reload this page.</p></section>')

    # Camera connectors: HDMI-to-CSI-2 bridges (set up in config.txt, so at the next boot)
    conns = camera_connectors()
    if conns:
        env = read_env()
        selects, restart = [], False
        for key, label, lanes in conns:
            want = env.get("PINDI_CSI_" + key, "")
            note, pending = csi_status(key, want)
            restart |= pending
            selects.append('<div><label>%s</label><select name="%s">%s</select>%s</div>' % (
                esc(label), key.lower(), options([c for c in CSI_LANES if not c[0] or c[0] in lanes], want),
                '<span class="hint block%s">%s</span>' % (" warn" if pending else "", esc(note)) if note else ""))
        want = csi_audio(env)
        note, pending = csi_audio_status(want)
        restart |= pending
        selects.append(
            '<div><label>HDMI audio (I2S)</label><select name="audio">%s</select>%s%s</div>' % (
                options([("", "Off")] + [(key, "From the bridge on %s" % label) for key, label, _ in conns], want),
                '<span class="hint block%s">%s</span>' % (" warn" if pending else "", esc(note)) if note else "",
                more('Wire the bridge&#39;s audio header to the Pi: SCK/BCK to GPIO 18 (pin 12), WS/LRCK to GPIO 19 '
                     '(pin 35), SD/DATA to GPIO 20 (pin 38), GND to GND. One bridge only: the Pi has one set of I2S '
                     'pins.')))
        connectors = (
            '<details class="cfg" id="csi"%s><summary>Camera connectors%s</summary><p class="hint">An '
            'HDMI-to-CSI-2 bridge (Toshiba TC358743 boards, e.g. C779 or C790) on a camera connector works as an '
            'input like a USB capture card, once it is set up here and the device has restarted.</p>%s'
            '<form method="post" action="/csi">%s<div class="row">%s</div>'
            '<button>Save</button></form>%s</details>' % (
                " open" if restart else "", " &middot; restart needed" if restart else "",
                more('4 lanes need a board and ribbon cable with all four.'), hidden, "".join(selects),
                '<form method="post" action="/reboot" data-confirm="Reboot the device now?">%s<button '
                'class="secondary">Reboot now</button></form>' % hidden if restart else ""))
    else:
        connectors = ""
    parts.append('<section class="card" id="outgoing" data-pane="inputs"><h2>Outgoing streams</h2>'
                 '<p class="hint">Nothing is sent until you enable it on its input. An NDI stream appears on the '
                 'network as "%s (name)".</p>%s</section>' % (esc(ndi_host_name()), connectors))
    parts.extend(cards)

    # Recording to a USB drive
    rec = recording()
    rec_rows = "".join(
        '<dt>%s</dt><dd><span data-k="in%d.rec" class="state%s">%s</span></dd>' %
        (esc(i["name"]), i["slot"], " playing" if i["state"].startswith("recording") else "", esc(i["state"]))
        for i in rec["inputs"])
    rec_inputs = "".join(
        '<label class="check"><input type="checkbox" name="rec_%d" value="1"%s> %s%s</label>' %
        (i["slot"], " checked" if i["record"] else "", esc(i["name"]),
         "" if i["enabled"] else ' <span class="hint">(switched off on its card: not captured)</span>')
        for i in rec["inputs"]) or '<p class="hint">No inputs set up yet.</p>'
    eject = ""
    if rec["drive"]:
        eject = ('<form method="post" action="/recording/eject" data-confirm="Stop recording and unmount the drive? '
                 'Recording starts again when a drive is plugged in.">%s<button class="secondary">Stop recording and '
                 'eject the drive</button></form>' % hidden)
    parts.append(
        '<section class="card" id="recording" data-pane="inputs"><h2>Recording to a USB drive</h2>'
        '<dl><dt>State</dt><dd><span data-k="rec.state" class="state">%s</span></dd>'
        '<dt>Drive</dt><dd data-k="rec.drive">%s</dd>%s</dl>%s'
        '<details class="cfg" id="rec-cfg"><summary>Settings</summary>'
        '<form method="post" action="/recording">%s'
        '<label class="check"><input type="checkbox" name="on" value="1"%s> Record automatically when a USB drive is '
        'plugged in</label>'
        '<h3 class="group">Inputs to record</h3>%s'
        '<div class="row"><div><label>Video bit rate (kbit/s)</label><input type="number" name="kbps" min="2000" '
        'max="25000" step="500" value="%s" placeholder="Automatic"><span class="hint block">Automatic: about 10 '
        'Mbit/s at 1080p30, 4.5 GB an hour.</span></div></div>'
        '<button>Save recording settings</button></form></details></section>' %
        (esc(rec["state"]), esc(rec["drive_text"]), rec_rows,
         more('Each input is recorded as H.264 video with its sound (uncompressed PCM, SMPTE 302M) in an MPEG '
              'transport stream: <code>PiNDI/&lt;date&gt;_&lt;time&gt;_&lt;input&gt;.ts</code> on the drive. VLC and '
              'ffmpeg play them; for an editor, convert first, e.g. <code>ffmpeg -i in.ts -c:v copy -c:a pcm_s16le '
              'out.mov</code>. Recording starts by itself when the drive is plugged in (also at power-up) and the '
              'input has a picture. Just pull the plug when you are done: the file is saved every second, so at '
              'most the last second is lost, and the drive is checked and repaired the next time it is plugged '
              'in. A new file starts every 30 minutes (FAT32 drives hold files up to 4 GB), and whenever the '
              'picture comes back after the HDMI source was unplugged. When the drive is nearly full, recording '
              'stops. exFAT, FAT32, NTFS and ext4 drives work. Without network time the clock (and the file '
              'names) can be off after a power cut; files are never overwritten. The Pi&#39;s one H.264 encoder '
              'manages about 1080p30 in all: an input sent as NDI|HX, RTP or SRT shares it with its recording.') +
         eject, hidden, " checked" if rec["on"] else "", rec_inputs, esc(rec["kbps"])))

    # Device settings
    env = read_env()
    ns = ndi_settings()
    licence_fields = ""
    if ndi_advanced():
        licence_fields = (
            '<div class="row"><div><label>NDI Advanced SDK licence: vendor name</label><input type="text" '
            'name="vendor_name" value="%s" maxlength="200"></div><div><label>Vendor ID</label><input type="text" '
            'name="vendor_id" value="%s" maxlength="200"><span class="hint block">%s</span></div></div>' %
            (esc(ns["vendor_name"]), esc(ns["vendor_id"]),
             "From NDI (licensing@ndi.video). Without it the Advanced SDK is the evaluation: NDI|HX video stops "
             "after 30 minutes." if not ns["vendor_id"] else "Licensed: NDI|HX runs without a time limit."))
    parts.append(
        '<section class="card" id="settings" data-pane="settings"><h2>Device settings</h2>'
        '<form method="post" action="/device">%s'
        '<div class="row"><div><label>Device name</label><input type="text" name="name" value="%s" maxlength="63" '
        'required><span class="hint block">In NDI source names, and the host name %s.local.</span></div>'
        '<div><label>Time zone</label><select name="timezone">%s</select></div></div>'
        '<h3 class="group">NDI</h3><div class="row">'
        '<div><label>Discovery Server (optional)</label><input type="text" name="discovery" value="%s" '
        'placeholder="e.g. 192.168.1.10" maxlength="200"><span class="hint block">Instead of mDNS. Several: comma '
        'separated.</span></div>'
        '<div><label>Receive transport</label><select name="transport">%s</select>%s</div>'
        '<div><label>Groups to receive from</label><input type="text" name="recv_groups" value="%s" '
        'placeholder="Public" maxlength="200"></div>'
        '<div><label>Groups to send to</label><input type="text" name="send_groups" value="%s" '
        'placeholder="Public" maxlength="200"></div></div>'
        '%s'
        '<label class="check"><input type="checkbox" name="net_buffers" value="1"%s> Large network buffers '
        '<span class="hint">(recommended)</span></label>%s'
        '<h3 class="group">Schedule</h3><div class="row">'
        '<div><label>Reboot every day at (optional)</label><input type="time" name="reboot_at" value="%s">'
        '<span class="hint block">Empty = never.</span>%s</div>'
        '<div><label>Install OS updates every day at (optional)</label><input type="time" name="os_update_at" '
        'value="%s"><span class="hint block">Empty = never (the default). Needs internet access.</span>%s'
        '</div></div>'
        '<h3 class="group">Splash screen</h3>'
        '<label class="check"><input type="checkbox" name="splash_info" value="1"%s> Show IP address, serial '
        'and status on it</label>'
        '<label class="check"><input type="checkbox" name="frame_timeout" value="1"%s> Show it when a '
        'connected source stops sending video for 10 s</label>%s'
        '<button>Save device settings</button></form></section>' %
        (hidden, esc(device_name()), esc(socket.gethostname()),
         options([(z, esc(z)) for z in timezones()], current_timezone()),
         esc(ns["discovery"]), options(TRANSPORTS, ns["transport"]),
         more('TCP rides out lost packets; with UDP a busy network can stall the audio for a second or more.'),
         esc(ns["recv_groups"]), esc(ns["send_groups"]), licence_fields,
         "" if env.get("PINDI_NET_BUFFERS") == "0" else " checked",
         more('Off: the system&#39;s own 208 KB, which drops video and audio packets when sending 1080p to more '
              'than one receiver.'),
         esc(reboot_time()), more('A daily reboot clears any slow build-up on installations that run for months.'),
         esc(os_update_time()), more('Security fixes for Raspberry Pi OS, from the internet; set it before the '
                                     'daily reboot, outside show times.'),
         "" if env.get("PINDI_SPLASH_INFO") == "0" else " checked",
         " checked" if (env.get("PINDI_FRAME_TIMEOUT_MS") or "0") not in ("", "0") else "",
         more('Off: keep the last picture, e.g. for screen captures that only send on change.')))
    api = (
        '<section class="card" id="api" data-pane="system"><h2>HTTP API</h2><p class="hint">For control systems '
        '(e.g. Bitfocus Companion, Crestron) and scripts. Send the token as <code>Authorization: Bearer '
        '&lt;token&gt;</code>.</p>'
        '<dl><dt>Token</dt><dd><code>%s</code>%s</dd></dl>'
        '<details class="more"><summary>Commands</summary><dl><dt>Status</dt><dd><code>GET /api/v1/status</code>'
        '</dd><dt>Switch</dt><dd><code>POST /api/v1/outputs/1/source</code> with <code>{"stream": "CAM 2", '
        '"source_ip": ""}</code></dd><dt>Identify</dt><dd><code>POST /api/v1/identify</code> with '
        '<code>{"output": 1}</code> (0 = all)</dd><dt>Restart</dt><dd><code>POST /api/v1/restart</code></dd>'
        '<dt>Shut down</dt><dd><code>POST /api/v1/shutdown</code> (it stays off until its power is cycled)</dd>'
        '</dl></details><form method="post" action="/api-token" data-confirm="Generate a new API token? The current '
        'one stops working.">%s<button class="secondary">New token</button></form></section>' %
        (esc(session["secrets"]["api_token"]),
         '<span class="hint block warn">%s</span>' % esc(session["secrets"]["token_note"])
         if session["secrets"]["token_note"] else "", hidden))
    cert = certificate_html(hidden)
    if cert:
        api += '<section class="card" id="tls" data-pane="system">%s</section>' % cert

    # Network
    cfg = read_network_config()
    wired = net if net["iface"] in ether_interfaces() else live_network(wifi=False)  # this card is the cable's
    fill = cfg if not cfg["dhcp"] else {"address": wired["address"], "prefix": wired["prefix"],
                                         "gateway": wired["gateway"], "dns": wired["dns"]}
    mask = ""
    if fill["prefix"]:
        try:
            mask = str(ipaddress.IPv4Network("0.0.0.0/%s" % fill["prefix"]).netmask)
        except ValueError:
            pass
    parts.append(
        '<section class="card" id="network" data-pane="settings"><h2>Network</h2><form method="post" action="/network">%s'
        '<div class="radio"><label><input type="radio" name="mode" value="dhcp" %s> Automatic (DHCP)</label>'
        '<label><input type="radio" name="mode" value="static" id="mode-static" %s> Static IP</label></div>'
        '<div id="static-fields"><div class="row"><div><label>IP address</label>'
        '<input type="text" name="address" value="%s" placeholder="192.168.1.50"></div>'
        '<div><label>Subnet mask</label><input type="text" name="netmask" value="%s" placeholder="255.255.255.0"></div>'
        '<div><label>Gateway</label><input type="text" name="gateway" value="%s" placeholder="192.168.1.1"></div>'
        '<div><label>DNS servers</label><input type="text" name="dns" value="%s" placeholder="192.168.1.1, 1.1.1.1">'
        '</div></div></div>'
        '<label>NTP time servers (optional)</label><input type="text" name="ntp" value="%s" '
        'placeholder="e.g. 192.168.1.1 or time.example.com">'
        '<p class="hint">After applying, open the device at its new address within %d seconds and press '
        '<b>Keep</b>, otherwise the previous settings come back.</p>%s'
        '<button>Apply network settings</button></form></section>' %
        (hidden, "checked" if cfg["dhcp"] else "", "" if cfg["dhcp"] else "checked",
         esc(fill["address"]), esc(mask), esc(fill["gateway"]), esc(", ".join(fill["dns"])),
         esc(", ".join(cfg["ntp"])), ROLLBACK_SECONDS,
         more('The current IP is always shown on the splash screen. For time, the public pool.ntp.org servers '
              'are always tried as well; add a local server for sites without internet access. An accurate clock '
              'is needed for the sender &rarr; screen latency figure.')))

    # Wi-Fi
    wifi = session["secrets"]["wifi"]  # the configuration file is root's
    wifi_on = wifi_enabled()
    country = wifi["country"] or timezone_country()
    ssids = session["secrets"]["ssids"]
    reboot = ""
    if wifi_needs_reboot():
        reboot = ('<form method="post" action="/reboot" data-confirm="Reboot the device now?">%s'
                  '<button class="secondary">Reboot now</button></form>' % hidden)
    parts.append(
        '<section class="card" id="wifi" data-pane="settings"><h2>Wi-Fi</h2><dl><dt>Status</dt><dd>%s</dd></dl>'
        '<form method="post" action="/wifi">%s'
        '<label class="check"><input type="checkbox" name="enabled" value="1"%s> Wi-Fi on <span class="hint">'
        '(off: the Wi-Fi hardware is switched off, so the device starts faster)</span></label>'
        '<div class="row"><div><label>Network name (SSID)</label><input type="text" name="ssid" value="%s" '
        'maxlength="32" list="wifi-ssids" autocomplete="off"><datalist id="wifi-ssids">%s</datalist></div>'
        '<div><label>Password</label><input type="password" name="password" autocomplete="new-password" '
        'maxlength="64" placeholder="%s"></div>'
        '<div><label>Country</label><select name="country">%s</select></div></div>'
        '<label class="check"><input type="checkbox" name="open" value="1"%s> Open network (no password)</label>'
        '%s<button>Save Wi-Fi settings</button></form>%s</section>' %
        (wifi_state_text(), hidden, " checked" if wifi_on else "", esc(wifi["ssid"]),
         "".join('<option value="%s">' % esc(s) for s in ssids),
         "Saved &ndash; leave empty to keep it" if wifi["psk"] else "",
         options(([] if country else [("", "Choose...")]) + [(c, esc(n)) for c, n in countries()], country),
         " checked" if wifi_on and wifi["ssid"] and not wifi["psk"] else "",
         more('The address comes from DHCP. When both are connected the wired network is preferred. NDI video '
              'over Wi-Fi is unreliable: use it for this page, or where no cable reaches. Switching Wi-Fi on for '
              'the first time needs a reboot.%s' % (" Networks nearby are offered in the name field." if ssids
                                                    else "")), reboot))

    # Password
    parts.append(
        '<section class="card" id="password" data-pane="settings"><h2>Password</h2>'
        '<form method="post" action="/password">%s'
        '<label>Current password</label><input type="password" name="current" autocomplete="current-password" required>'
        '<div class="row"><div><label>New password</label><input type="password" name="new" '
        'autocomplete="new-password" required></div><div><label>Repeat new password</label>'
        '<input type="password" name="confirm" autocomplete="new-password" required></div></div>'
        '<p class="hint">Changes the password of <b>%s</b>.</p>'
        '<button>Change password</button></form></section>' % (hidden, esc(session["user"])))

    # System
    restores = []  # what the configuration guard put back in the last 7 days (newest first)
    for line in guard_history():
        f = line.split("\t")
        try:
            if len(f) == 4 and time.time() - time.mktime(time.strptime(f[0], "%Y-%m-%d %H:%M:%S")) < 7 * 86400:
                restores.append(f)
        except ValueError:
            pass
    guard_note = ""
    if restores:
        guard_note = ('<p class="msg warn">The configuration was damaged or changed outside PiNDI and was put back '
                      'from its verified copy:<br>%s<br>If this happens again, replace the memory card.</p>' %
                      "<br>".join(esc("%s: %s (%s)%s" % ("PiNDI settings" if p == ENV_FILE else os.path.basename(p), w,
                                                         t, "" if r == "restored" else " - putting it back failed"))
                                  for t, p, w, r in restores[:5]))
    parts.append(
        '<section class="card" id="system" data-pane="system"><h2>System</h2>%s'
        '<div class="buttons"><form class="inline" method="post" action="/identify">%s'
        '<input type="hidden" name="n" value="0"><button class="secondary">Identify all screens</button></form>'
        '<form class="inline" method="post" action="/restart">%s'
        '<button class="secondary">Restart video</button></form>'
        '<form class="inline" method="post" action="/reboot" data-confirm="Reboot the device now?">%s'
        '<button class="danger">Reboot</button></form></div>'
        '<div class="buttons"><a class="button secondary" href="/logs">View logs</a>'
        '<a class="button secondary" href="/diagnostics">Download diagnostics</a>'
        '<a class="button secondary" href="/backup">Download settings backup</a></div>'
        '<details class="cfg" id="sys-update"><summary>Software update (PiNDI %s)</summary>'
        '<form method="post" action="/update" id="update-form" data-confirm="Install this update? Video '
        'stops and the device reboots when it is done.">%s'
        '<input type="file" id="update-file" accept=".tar.gz,.tgz,application/gzip">'
        '<input type="hidden" name="package" id="update-data"><label class="check"><input type="checkbox" '
        'name="downgrade" value="1"> Allow an older version</label><p class="hint">Settings are kept.</p>%s'
        '<button class="secondary" id="update-button" disabled>Install update</button> '
        '<a href="/update">Last update log</a></form>'
        '<div class="buttons"><form class="inline" method="post" action="/os-update" data-confirm="Download and '
        'install operating-system updates now? Video keeps running; it needs internet access.">%s'
        '<button class="secondary">Install OS updates now</button></form>'
        '<a class="button secondary" href="/os-update">OS update log</a></div></details>'
        '<details class="cfg" id="sys-restore"><summary>Restore or reset settings</summary>'
        '<form method="post" action="/restore" id="restore-form">%s<label>Restore settings from a backup file'
        '</label><input type="file" id="restore-file" accept=".json,application/json">'
        '<input type="hidden" name="backup" id="restore-data">%s'
        '<button class="secondary" id="restore-button" disabled>Restore</button></form>'
        '<form method="post" action="/reset" data-confirm="Reset all PiNDI settings (outputs, '
        'outgoing streams, device and NDI settings) to the defaults? Network settings and passwords are kept.">'
        '%s<button class="danger">Reset settings to the defaults</button></form></details></section>' %
        (guard_note, hidden, hidden, hidden, esc(version()), hidden,
         more('An update package is made and signed with <code>make-update.sh</code>; packages without a valid '
              'signature are refused.'), hidden, hidden,
         more('Restores outputs, outgoing streams, device and NDI settings. Network settings are restored too, with '
              'the usual automatic rollback. A backup from another device is used as a template: this device keeps '
              'its own name and network settings. A backup contains the NDI licence (vendor ID) if one is set: keep '
              'it private. Wi-Fi passwords and the API token are not in it.'), hidden))
    parts.append(api)

    return page("PiNDI", "".join(parts), session["user"], csrf)


# ---------------------------------------------------------------- actions

ROTATIONS = [("0", "0&deg; (normal)"), ("180", "180&deg; (upside down)")]
BRIGHTNESSES = [(str(v), "Normal" if v == 0 else "%+d" % v) for v in range(-50, 51, 10)]
MIRRORS = [("none", "None"), ("horizontal", "Horizontal (left/right)"), ("vertical", "Vertical (top/bottom)")]
BANDWIDTHS = [("highest", "Full quality"), ("lowest", "Low-bandwidth preview")]
VIAS = [("auto", "Automatic"), ("ndi", "NDI only"), ("srt", "H.264 over SRT only")]
# A PiNDI input offers H.264 over SRT to PiNDI decoders on port 9100 + its slot (pindi-sender's offer_open).
OFFER_PORTS = set(range(9101, 9109))
PACINGS = [("fast", "Lowest delay"), ("smooth", "Smooth (experimental)")]
STANDBYS = [("0", "Never (always show the splash)"), ("1", "After 1 minute"), ("5", "After 5 minutes"),
            ("15", "After 15 minutes"), ("30", "After 30 minutes"), ("60", "After 1 hour")]
LEGACY_OUT1 = ("STREAM", "SOURCE_IP", "ROTATE", "MIRROR", "MODE")


def audio_choices():
    choices = [("hdmi", "HDMI (this output)")]
    if "Raspberry Pi 5" not in MODEL and "Raspberry Pi 500" not in MODEL:
        choices.append(("analog", "Headphone jack"))
    return choices + [("off", "Off")]


def mode_choices(o):
    """[(value, label)] for an output's display mode: automatic plus what the monitor offers."""
    choices = [("", "Automatic (monitor's preferred, up to 1080p)")]
    for m in o["modes"]:
        w, h, r = map(int, re.split(r"[x@]", m))
        note = " (monitor's preferred)" if m == o["preferred_mode"] else ""
        if w * h > 1920 * 1200 and "Raspberry Pi 3" in MODEL:
            note += " (too big for a Pi 3)"
        choices.append((m, "%d&times;%d @ %d Hz%s" % (w, h, r, note)))
    if o["mode_setting"] and o["mode_setting"] not in o["modes"]:
        choices.append((o["mode_setting"], esc(o["mode_setting"]) + " (not offered by this monitor)"))
    return choices


def valid_name(s):
    return len(s) <= 200 and not any(ord(c) < 32 for c in s)


def act_output(form):
    try:
        n = int(form.get("n", ""))
    except ValueError:
        return ("err", "Unknown output.")
    if n not in [o["n"] for o in outputs()]:
        return ("err", "Unknown output.")
    keys = ("ENABLED", "STREAM", "SOURCE_IP", "ROTATE", "MIRROR", "BANDWIDTH", "MODE", "AUDIO", "AUDIO_DELAY_MS",
            "BACKUP_STREAM", "STANDBY_MIN", "CEC", "CEC_REMOTE", "BRIGHTNESS", "PACING", "OVERLAY",
            "OVERLAY_SOURCE_IP", "VIA", "LOW_DELAY")
    updates = {"PINDI_OUT%d_%s" % (n, k): "" for k in keys}
    if n == 1:  # settings from before multi-output support
        updates.update({"PINDI_" + k: "" for k in LEGACY_OUT1})
    if not form.get("reset"):
        enabled = form.get("enabled") == "1"
        stream = form.get("stream", "").strip()
        source_ip = form.get("source_ip", "").strip()
        rotate, mirror = form.get("rotate", "0"), form.get("mirror", "none")
        bandwidth = form.get("bandwidth", "highest")
        standby = form.get("standby", "0")
        if standby not in dict(STANDBYS):
            return ("err", "Invalid display-off setting.")
        audio = form.get("audio", "hdmi")
        if audio not in dict(audio_choices()):
            return ("err", "Invalid audio output.")
        try:
            audio_delay = int(form.get("audio_delay") or 80)
        except ValueError:
            return ("err", "The audio delay must be a number of milliseconds.")
        if not 20 <= audio_delay <= 1000:
            return ("err", "The audio delay must be between 20 and 1000 ms.")
        mode = form.get("display_mode", "")
        if mode and not re.match(r"^\d{3,4}x\d{3,4}@\d{2,3}$", mode):
            return ("err", "Invalid display mode.")
        backup = form.get("backup", "").strip()
        overlay, overlay_ip = form.get("overlay", "").strip(), form.get("overlay_ip", "").strip()
        err = check_stream(stream) or check_stream(backup, backup=True) or check_overlay(overlay, overlay_ip)
        if err:
            return ("err", err)
        if source_ip:
            try:
                source_ip = str(ipaddress.IPv4Address(source_ip))
            except ValueError:
                return ("err", "Source IP must be an IPv4 address, or empty for any host.")
        err = enabled and port_clash(read_env(), n, stream, source_ip)
        if err:
            return ("err", err)
        brightness = form.get("brightness", "0")
        pacing = form.get("pacing", "fast")
        via = form.get("via", "auto")
        if via not in dict(VIAS):
            return ("err", "Invalid choice for streams from other PiNDIs.")
        if (rotate not in dict(ROTATIONS) or mirror not in dict(MIRRORS) or bandwidth not in dict(BANDWIDTHS) or
                brightness not in dict(BRIGHTNESSES) or pacing not in dict(PACINGS)):
            return ("err", "Invalid display setting.")
        updates.update({
            "PINDI_OUT%d_ENABLED" % n: "" if enabled else "0",
            "PINDI_OUT%d_STREAM" % n: "" if stream == default_out_stream(n) else stream,
            "PINDI_OUT%d_SOURCE_IP" % n: source_ip,
            "PINDI_OUT%d_ROTATE" % n: "" if rotate == "0" else rotate,
            "PINDI_OUT%d_MIRROR" % n: "" if mirror == "none" else mirror,
            "PINDI_OUT%d_BRIGHTNESS" % n: "" if brightness == "0" else brightness,
            "PINDI_OUT%d_PACING" % n: "" if pacing == "fast" else pacing,
            "PINDI_OUT%d_VIA" % n: "" if via == "auto" else via,
            "PINDI_OUT%d_LOW_DELAY" % n: "1" if form.get("low_delay") == "1" else "",
            # Stored as chosen: not left to the shared PINDI_BANDWIDTH default (other outputs keep theirs).
            "PINDI_OUT%d_BANDWIDTH" % n: bandwidth,
            "PINDI_OUT%d_MODE" % n: mode,
            "PINDI_OUT%d_BACKUP_STREAM" % n: backup,
            "PINDI_OUT%d_OVERLAY" % n: overlay,
            "PINDI_OUT%d_OVERLAY_SOURCE_IP" % n: overlay_ip if overlay else "",
            "PINDI_OUT%d_STANDBY_MIN" % n: "" if standby == "0" else standby,
            "PINDI_OUT%d_CEC" % n: "1" if form.get("cec") == "1" else "",
            "PINDI_OUT%d_CEC_REMOTE" % n: "1" if form.get("cec_remote") == "1" else "",
            "PINDI_OUT%d_AUDIO" % n: "" if audio == "hdmi" else audio,
            "PINDI_OUT%d_AUDIO_DELAY_MS" % n: "" if audio_delay == 80 else str(audio_delay),
        })
    before = read_env()
    write_env(updates)
    after = read_env()
    source_keys = {"PINDI_OUT%d_%s" % (n, k) for k in ("STREAM", "SOURCE_IP", "BACKUP_STREAM")}
    if n == 1:
        source_keys |= {"PINDI_STREAM", "PINDI_SOURCE_IP"}
    changed = {k for k in set(before) | set(after) if before.get(k) != after.get(k)}

    def bandwidth_of(env):
        return out_setting(env, n, "BANDWIDTH", env.get("PINDI_BANDWIDTH") or "highest").lower()
    if bandwidth_of(before) == bandwidth_of(after):  # e.g. an inherited default now stored: no restart for it
        changed.discard("PINDI_OUT%d_BANDWIDTH" % n)
    o = next(o for o in outputs() if o["n"] == n)
    if changed and changed <= source_keys and o["enabled"] and o["state"] != "player not running":
        # Only the source changed: switch live, without restarting the player.
        write_switch(n, o["stream"], o["source_ip"], o["backup"])
        shown = srt_shown(o["stream"]) or default_out_stream(n)
        log("output %d: switching to %s from %s" % (n, shown, o["source_ip"] or "any"))
        return ("ok", "Output %d is switching to %s%s." % (
            n, shown, " from " + o["source_ip"] if o["source_ip"] else ""))
    if not changed:
        return ("ok", "Output %d: nothing changed." % n)
    later(0.5, run, "systemctl", "restart", "pindi.service")
    if not o["enabled"]:
        log("output %d: disabled" % n)
        return ("ok", "Output %d disabled. The player is restarting." % n)
    shown = srt_shown(o["stream"]) or default_out_stream(n)
    log("output %d: stream=%s ip=%s rotate=%s mirror=%s bandwidth=%s" % (
        n, shown, o["source_ip"] or "any", o["rotate"], o["mirror"], o["bandwidth"]))
    return ("ok", "Output %d saved: %s from %s, rotation %s°, mirror %s, %s. The player is restarting." % (
        n, shown, o["source_ip"] or "any host", o["rotate"], o["mirror"],
        dict(BANDWIDTHS)[o["bandwidth"]].lower()))


def act_mixer(form):
    """Mixer mode's settings: on/off, the sources, the overlay, each output's role. Restarts the player."""
    outs = [o["n"] for o in outputs()]
    on = form.get("on") == "1"
    updates = {"PINDI_MIXER": "1" if on else ""}
    used = 0
    for k in range(1, MIX_SRC + 1):
        stream = form.get("src%d" % k, "").strip()
        ip = form.get("src%d_ip" % k, "").strip()
        label = form.get("src%d_label" % k, "").strip()
        err = check_mixer_source(stream, ip, label, k)
        if err:
            return ("err", err)
        if ip:
            ip = str(ipaddress.IPv4Address(ip))
        used += bool(stream)
        updates.update({"PINDI_MIXER_SRC%d" % k: stream, "PINDI_MIXER_SRC%d_IP" % k: ip if stream else "",
                        "PINDI_MIXER_SRC%d_LABEL" % k: label if stream else ""})
    ovl, ovl_ip = form.get("overlay", "").strip(), form.get("overlay_ip", "").strip()
    err = check_overlay(ovl, ovl_ip, "overlay")
    if err:
        return ("err", err)
    updates.update({"PINDI_MIXER_OVERLAY": ovl, "PINDI_MIXER_OVERLAY_IP": ovl_ip if ovl else ""})
    fade = _mixer_num(form.get("fade_ms", "1000"))
    if fade not in MIXER_FADES:
        return ("err", "Invalid crossfade length.")
    updates["PINDI_MIXER_FADE_MS"] = "" if fade == 1000 else str(fade)
    pfps, tfps = _mixer_num(form.get("preview_fps", "30")), _mixer_num(form.get("thumb_fps", "15"))
    if pfps not in dict(MIXER_PREVIEW_FPS) or tfps not in dict(MIXER_THUMB_FPS):
        return ("err", "Invalid frame rate.")
    updates["PINDI_MIXER_PREVIEW_FPS"] = "" if pfps == 30 else str(pfps)
    updates["PINDI_MIXER_THUMB_FPS"] = "" if tfps == 15 else str(tfps)
    gfps = _mixer_num(form.get("program_fps", "0"))
    if gfps not in dict(MIXER_PROGRAM_FPS):
        return ("err", "Invalid frame rate.")
    updates["PINDI_MIXER_PROGRAM_FPS"] = "" if gfps == 0 else str(gfps)
    updates["PINDI_MIXER_NDI_PROGRAM_FPS"] = ""  # its first name
    ndi_on = []
    for k, name in MIXER_NDI:
        updates["PINDI_MIXER_NDI_" + name] = "" if form.get("ndi_" + k) == "1" else "0"
        if form.get("ndi_" + k) == "1":
            ndi_on.append(name)
    roles = {}
    for n in outs:
        role = form.get("role%d" % n, "")
        if role not in dict(MIXER_ROLES):
            return ("err", "Invalid mixer role for output %d." % n)
        roles[n] = role
        updates["PINDI_OUT%d_MIXER" % n] = role
        if on and role:  # a disabled output shows nothing, mixer or not: a role switches it on
            updates["PINDI_OUT%d_ENABLED" % n] = ""
    if on and not used:
        return ("err", "Set up at least one source for the mixer (or switch mixer mode off).")
    if on and not any(roles.values()) and not ndi_on:
        return ("err", "Give at least one output a mixer role (program, preview or multiview), or send an NDI "
                       "output.")
    before = read_env()
    write_env(updates)
    if before == read_env():
        return ("ok", "Mixer: nothing changed.")
    later(0.5, run, "systemctl", "restart", "pindi.service")
    if not on:
        log("mixer: off")
        return ("ok", "Mixer mode off: every output plays its own stream again. The player is restarting.")
    shows = ["output %d shows the %s" % (n, r) for n, r in roles.items() if r]
    if ndi_on:
        shows.append("NDI output%s %s" % ("" if len(ndi_on) == 1 else "s", ", ".join(ndi_on)))
    log("mixer: on, %d source%s, %s" % (used, "" if used == 1 else "s", ", ".join(shows)))
    return ("ok", "Mixer saved: %d source%s, %s. The player is restarting; what was on air stays on air." % (
        used, "" if used == 1 else "s", ", ".join(shows)))


def act_mixer_set(form):
    """The control page: preview, program, cut, overlay (see mixer_apply). Answered with the state, as JSON."""
    code, result = mixer_apply(form)
    if code == 200:
        log("mixer: program %d, preview %d, overlay %s%s%s" % (
            result["program"], result["preview"], "on" if result["overlay"] else "off",
            ", by crossfade" if _mixer_bool(form.get("auto") or False) else "", ", BLANK" if result["blank"] else "")
            + (", FROZEN" if result["freeze"] else ""))
    return {"json": result, "code": code}


def act_outgoing(form):
    device = form.get("device", "")
    known = {i["id"]: i for i in inputs()}
    if device not in known:
        return ("err", "Unknown capture device.")
    inp = known[device]
    try:
        slot = int(form.get("slot", "0"))
    except ValueError:
        slot = 0
    if inp["slot"]:
        slot = inp["slot"]
    elif not 1 <= slot <= 8 or slot in configured_inputs(read_env()):
        return ("err", "No free slot for another outgoing stream.")
    keys = ["PINDI_IN%d_%s" % (slot, k) for k in ("ENABLED", "DEVICE", "NAME", "MODE", "AUDIO", "CODEC", "RANGE",
                                                   "AUDIO_SYNC", "RTP_DEST", "SRT_URL", "KBPS", "ANTIFLICKER",
                                                   "SHUTTER", "DEFLICKER", "DEFLICKER_STRENGTH", "OFFER_SRT")]
    if form.get("remove"):
        write_env({k: "" for k in keys + ["PINDI_IN%d_RECORD" % slot]})
        msg = "Forgot %s." % inp["label"]
    else:
        name = form.get("name", "").strip()
        mode = form.get("mode", "")
        if inp.get("csi"):  # an HDMI bridge: the source sets the mode; sound only over I2S; no camera settings
            form = dict(form, range="full", antiflicker="", shutter="")
            if inp["csi"] != csi_audio(read_env()):
                form.update(audio="off", audio_sync="on")
            mode = ""
        if not valid_name(name) or len(name) > 100:
            return ("err", "Invalid NDI stream name.")
        if mode and mode not in dict(inp["modes"]) and mode != inp["mode"]:
            return ("err", "That capture mode is not offered by the device.")
        enabled = form.get("enabled") == "1"
        audio = form.get("audio", "auto")
        if audio not in ("auto", "off"):
            return ("err", "Invalid audio setting.")
        codec = form.get("codec", "speedhq")
        if codec not in dict(CODECS) or (codec == "hx" and not hx_send_available()) or (
                codec in H264_CODECS and not h264_encoder()) or (codec == "srt" and not srt_available()):
            return ("err", "Invalid codec.")
        # The RTP and SRT fields are checked for their codec only; with another codec, valid values are kept
        # for switching back.
        dest, srt, kbps = (form.get("rtp_dest", "").strip(), form.get("srt_url", "").strip(),
                           form.get("kbps", "").strip())
        try:
            dest = rtp_dest(dest) if dest or codec == "rtp" else ""
        except ValueError as e:
            if codec == "rtp":
                return ("err", str(e))
            dest = ""
        try:
            if codec == "srt" and not srt:
                raise ValueError("The SRT address is missing: srt://:<port> to listen, or srt://<receiver>:<port>.")
            if len(srt) > 255:
                raise ValueError("The SRT address is too long.")
            if srt and not srt_url(srt):
                raise ValueError("The SRT address starts with srt://.")
        except ValueError as e:
            if codec == "srt":
                return ("err", str(e))
            srt = ""
        mine = own_ports(srt) if enabled and codec == "srt" else set()
        if mine & OFFER_PORTS:
            return ("err", "Ports 9101-9108 carry this device's streams to other PiNDIs: use another port.")
        env = read_env()
        for m in range(1, 9):
            if mine and out_setting(env, m, "ENABLED") != "0" and mine & own_ports(out_setting(env, m, "STREAM")):
                return ("err", "Output %d already receives on this port: use another port." % m)
        for other, s in configured_inputs(env).items():
            if (mine and other != slot and s.get("ENABLED") == "1" and s.get("CODEC") == "srt" and
                    mine & own_ports(s.get("SRT_URL", ""))):
                return ("err", "Input %d already sends SRT on this port: use another port." % other)
        if kbps and not (kbps.isdigit() and 500 <= int(kbps) <= 25000):
            if codec in H264_CODECS:
                return ("err", "The bit rate must be between 500 and 25000 kbit/s, or empty for automatic.")
            kbps = ""
        # Offered unless switched off; kept as it was where the form has no such box (no H.264 encoder or libsrt).
        if h264_encoder() and srt_available():
            offer = form.get("offer_srt") == "1"
        else:
            offer = configured_inputs(env).get(slot, {}).get("OFFER_SRT", "") != "off"
        rng = form.get("range", "full")
        if rng not in dict(RANGES):
            return ("err", "Invalid picture levels.")
        audio_sync = form.get("audio_sync", "on")
        if audio_sync not in dict(AUDIO_SYNCS):
            return ("err", "Invalid audio timing.")
        antiflicker, shutter, deflicker, strength = (form.get("antiflicker", ""), form.get("shutter", ""),
                                                     form.get("deflicker", "off"),
                                                     form.get("deflicker_strength", "normal"))
        if (antiflicker not in dict(ANTIFLICKERS) or shutter not in dict(SHUTTERS) or
                deflicker not in dict(DEFLICKERS) or strength not in dict(DEFLICKER_STRENGTHS)):
            return ("err", "Invalid flicker setting.")
        write_env(dict(zip(keys, ["1" if enabled else "0", device,
                                  "" if name == default_in_stream(slot) else name, mode,
                                  "" if audio == "auto" else audio, "" if codec == "speedhq" else codec,
                                  "" if rng == "full" else rng, "" if audio_sync == "on" else audio_sync,
                                  dest, srt, kbps, antiflicker, shutter, "" if deflicker == "off" else deflicker,
                                  "" if strength == "normal" else strength, "" if offer else "off"])))
        if not enabled:
            msg = "%s is not sent." % inp["label"]
        elif codec == "rtp":
            msg = "%s will be sent as H.264 RTP to %s." % (inp["label"], dest)
        elif codec == "srt":
            u = srt_url(srt)
            msg = "%s will be sent as H.264 SRT: %s." % (
                inp["label"], "receivers can call port %d" % u["port"] if u["listen"] else "calling " + srt_shown(srt))
        else:
            msg = "%s will be sent as \"%s\"." % (inp["label"], name or default_in_stream(slot))
    log("outgoing: slot %d %s" % (slot, msg))
    later(0.5, restart_sender)
    return ("ok", msg)


def restart_sender():
    run("systemctl", "restart", "pindi-sender.service")
    restart_recorder()  # the input's name (in the file names) or whether it is captured may have changed


def act_recording(form):
    on = form.get("on") == "1"
    kbps = form.get("kbps", "").strip()
    if kbps and not (kbps.isdigit() and 2000 <= int(kbps) <= 25000):
        return ("err", "The bit rate must be between 2000 and 25000 kbit/s, or empty for automatic.")
    updates = {"PINDI_REC": "" if on else "0", "PINDI_REC_KBPS": kbps}
    for slot in configured_inputs(read_env()):
        updates["PINDI_IN%d_RECORD" % slot] = "" if form.get("rec_%d" % slot) == "1" else "0"
    write_env(updates)
    log("recording: %s%s" % ("on" if on else "off", ", %s kbit/s" % kbps if kbps else ""))
    later(0.5, restart_recorder)
    if not on:
        return ("ok", "Recording is off.")
    return ("ok", "Recording settings saved. %s" % (
        "Recording starts again with them in a moment." if os.path.exists(USB_STATE) else
        "Recording starts when a USB drive is plugged in."))


def act_eject():
    dev = read_kv(USB_STATE).get("device", "")
    m = re.match(r"^/dev/([a-z0-9]+)$", dev)
    if not m:
        return ("err", "No USB drive is in use for recordings.")
    log("recording: eject %s requested" % dev)
    # pindi-usb@<partition>.service stops the recorder (the files are closed and synced) and unmounts. Through
    # systemd: this broker has a mount namespace of its own (PrivateTmp), an unmount here would not reach the system.
    r = run("systemctl", "stop", "pindi-usb@%s.service" % m.group(1))
    if os.path.exists(USB_STATE):
        return ("err", "The drive could not be unmounted: %s" % (r.stderr.strip() or "see the log"))
    return ("ok", "Recording stopped and the drive unmounted: it can be unplugged now. Recording starts again "
                  "when a drive is plugged in.")


def act_csi(form):
    updates = {}
    for key, label, lanes in camera_connectors():
        v = form.get(key.lower(), "")
        if v and v not in lanes:
            return ("err", "%s cannot take that setting." % label)
        updates["PINDI_CSI_" + key] = v
    if not updates:
        return ("err", "This device has no camera connector.")
    audio = form.get("audio", "")
    if audio and not updates.get("PINDI_CSI_" + audio):
        return ("err", "HDMI audio comes from a bridge: set one up on that connector first.")
    updates["PINDI_CSI_AUDIO"] = audio
    old = csi_audio(read_env())
    write_env(updates)
    changed = set_csi_overlays(read_env())
    log("camera connectors: %s%s" % (", ".join(csi_overlays(read_env())) or "nothing",
                                     ", audio from %s" % audio if audio else ""))
    if audio != old:  # the sender takes the sound card for the input on that connector
        later(0.5, run, "systemctl", "restart", "pindi-sender.service")
    return ("ok", "Camera connectors saved. Restart the device (Reboot now) to apply them." if changed else
            "Camera connectors saved." if audio != old else "Camera connectors saved (nothing changed).")


def act_network(form):
    ntp = [s for s in re.split(r"[\s,;]+", form.get("ntp", "").strip()) if s]
    for s in ntp:
        if not re.match(r"^[A-Za-z0-9]([A-Za-z0-9.-]{0,252})$", s):
            return ("err", "NTP server %s is not a valid host name or IP address." % s)
    if form.get("mode") == "dhcp":
        text = render_network_config(True, ntp=ntp)
        target = "DHCP"
    else:
        try:
            iface = ipaddress.IPv4Interface("%s/%s" % (form.get("address", "").strip(),
                                                       form.get("netmask", "").strip() or "24"))
        except ValueError:
            return ("err", "Enter a valid IP address and subnet mask (e.g. 255.255.255.0 or 24).")
        if iface.network.prefixlen < 31 and iface.ip in (iface.network.network_address,
                                                         iface.network.broadcast_address):
            return ("err", "%s is not a usable host address in that subnet." % iface.ip)
        gateway = form.get("gateway", "").strip()
        if gateway:
            try:
                gw = ipaddress.IPv4Address(gateway)
            except ValueError:
                return ("err", "Gateway must be an IPv4 address.")
            if gw not in iface.network:
                return ("err", "Gateway %s is not inside %s." % (gw, iface.network))
            gateway = str(gw)
        dns = []
        for d in re.split(r"[\s,;]+", form.get("dns", "").strip()):
            if not d:
                continue
            try:
                dns.append(str(ipaddress.IPv4Address(d)))
            except ValueError:
                return ("err", "DNS server %s is not an IPv4 address." % d)
        text = render_network_config(False, iface, gateway, dns, ntp)
        target = str(iface.ip)
    if text == read_text(NETWORK_FILE) and not NET.pending():
        return ("ok", "Network settings unchanged.")
    NET.apply(text, target)
    where = ("http://%s/" % target) if target != "DHCP" else "the address shown on the splash screen"
    return ("warn", "Applying new network settings. Open %s within %d seconds, sign in and press Keep." %
            (where, ROLLBACK_SECONDS))


def act_wifi(form):
    on = form.get("enabled") == "1"
    if not on:
        if not wifi_enabled():
            return ("ok", "Wi-Fi is off.")
        os.remove(WIFI_WANTS)
        set_wifi_overlay(False)
        if wifi_present():
            later(0.5, apply_wifi, False)
        log("wifi: off")
        return ("ok", "Wi-Fi is off. The Wi-Fi hardware is switched off completely at the next reboot.")
    ssid, passphrase = form.get("ssid", "").strip(), form.get("password", "")
    country = form.get("country", "")
    if not 1 <= len(ssid.encode()) <= 32 or any(ord(c) < 32 for c in ssid):
        return ("err", "Enter the Wi-Fi network name (at most 32 characters).")
    if country not in dict(countries()):
        return ("err", "Choose the country the device is used in (it sets the allowed Wi-Fi channels).")
    old = read_wifi_config()
    if form.get("open"):
        psk = ""
    elif passphrase:
        if not (8 <= len(passphrase) <= 63 and all(32 <= ord(c) < 127 for c in passphrase)) and \
                not re.match(r"^[0-9a-fA-F]{64}$", passphrase):
            return ("err", "A Wi-Fi password has 8 to 63 characters (letters, digits and symbols).")
        psk = wifi_psk(ssid, passphrase)
    elif ssid == old["ssid"] and old["psk"]:
        psk = old["psk"]  # empty password field: keep the stored key
    else:
        return ("err", "Enter the password of %s (or tick \"Open network\" if it has none)." % ssid)
    write_atomic(WIFI_CONF, render_wifi_config(ssid, psk, country), 0o600)
    write_atomic(WIFI_NETWORK_FILE, "# Written by the PiNDI web interface.\n[Match]\nName=%s\n\n[Network]\n"
                                    "DHCP=yes\n\n[DHCPv4]\nClientIdentifier=mac\n# Wired stays the preferred "
                                    "route.\nRouteMetric=2048\n\n[IPv6AcceptRA]\nRouteMetric=2048\n" % WIFI_IFACE)
    # The Pi OS image keeps Wi-Fi blocked until a country is set; systemd-rfkill restores that block at boot.
    os.makedirs(os.path.dirname(WIFI_DROPIN), exist_ok=True)
    write_atomic(WIFI_DROPIN, "# Written by the PiNDI web interface.\n[Service]\n"
                              "ExecStartPre=-/usr/sbin/rfkill unblock wifi\n")
    for name in os.listdir("/var/lib/systemd/rfkill") if os.path.isdir("/var/lib/systemd/rfkill") else []:
        if name.endswith(":wlan"):
            write_atomic("/var/lib/systemd/rfkill/" + name, "0\n")
    if not wifi_enabled():
        os.makedirs(os.path.dirname(WIFI_WANTS), exist_ok=True)
        os.symlink("/lib/systemd/system/wpa_supplicant@.service", WIFI_WANTS)
    set_wifi_overlay(True)
    log("wifi: on, network %s, country %s%s" % (ssid, country, "" if psk else ", open"))
    if not wifi_present():
        return ("warn", "Wi-Fi settings saved. Reboot the device to switch the Wi-Fi hardware on; it then "
                        "connects to %s." % ssid)
    later(0.5, apply_wifi, True)
    return ("ok", "Connecting to %s. The status below shows the result after a few seconds (reload the page)."
            % ssid)


def act_password(session, form):
    current, new, confirm = form.get("current", ""), form.get("new", ""), form.get("confirm", "")
    if not check_password(session["user"], current):
        time.sleep(1)
        return ("err", "Current password is wrong.")
    if new != confirm:
        return ("err", "The new passwords do not match.")
    if not new:
        return ("err", "The new password cannot be empty.")
    if any(c in new for c in ":\r\n\0"):
        return ("err", "The password cannot contain ':' or line breaks.")
    r = run("chpasswd", input="%s:%s\n" % (session["user"], new))
    if r.returncode:
        return ("err", "Could not change the password: %s" % r.stderr.strip())
    SESSIONS.drop_user(session["user"], keep=session)
    log("password changed for %s" % session["user"])
    return ("ok", "Password changed. Other sign-ins of %s were signed out." % session["user"])


def write_switch(n, stream, source_ip, backup):
    """Tell the running player to switch output n to another stream (see switch_poll in the player)."""
    write_atomic("%s/out%d.source" % (CTL_DIR, n),
                 "stream=%s\nsource_ip=%s\nbackup=%s\n" % (stream, source_ip, backup))


API_TOKEN_FILE = "/etc/pindi/api-token"
# Raised when the API gains something clients may check for (all still under /api/v1/, nothing removed):
# 2 = metrics and update state in the status, reboot, update, update log, thumbnails, token from a sign-in.
# 3 = shutdown.
# 4 = H.264 RTP and SRT: rtp:// and srt:// output streams, the inputs' codec, RTP destination and SRT address,
#     their SDP files.
# 5 = overlays: each output's "overlay" (stream, source_ip, state, source, video).
# 6 = mixer: POST /api/v1/mixer (preview, program, cut, overlay), "mixer" in the status.
API_VERSION = 6


def api_token(create=True):
    token = read_text(API_TOKEN_FILE).strip()
    if not token and create:
        token = secrets.token_urlsafe(24)
        os.makedirs(os.path.dirname(API_TOKEN_FILE), exist_ok=True)
        write_atomic(API_TOKEN_FILE, token + "\n", 0o600)
    return token


def api_status():
    """Machine-readable state, for control systems."""
    hl, hw = health()
    outs = []
    for o in outputs():
        outs.append({k: o[k] for k in ("n", "connector", "enabled", "state", "target", "source", "video",
                                        "format", "audio", "latency", "stream", "source_ip", "backup")})
        outs[-1]["stream"] = srt_shown(o["stream"])  # an SRT passphrase isn't given out
        outs[-1]["display"] = {"link": o["link"], "mode": o["mode"]}
        ov = overlay_status(o["n"]) if o["overlay"] and o["enabled"] else {"state": "", "source": "", "video": ""}
        outs[-1]["overlay"] = {"stream": o["overlay"], "source_ip": o["overlay_ip"], **ov}
    # Configured inputs and their status files only: no device enumeration (control systems poll this).
    ins = []
    for slot, conf in sorted(configured_inputs(read_env()).items()):
        enabled = conf.get("ENABLED") == "1"
        st = read_kv("%s/in%d.status" % (RUN_DIR, slot)) if enabled else {}
        ins.append({"slot": slot, "device": conf["DEVICE"], "present": os.path.exists(conf["DEVICE"]),
                    "enabled": enabled, "name": conf.get("NAME") or default_in_stream(slot),
                    "state": st.get("state", "starting") if enabled else "off", "mode": st.get("mode", ""),
                    "fps": st.get("fps", ""), "audio": st.get("audio", ""),
                    "on_air": "ON AIR" in st.get("state", ""), "codec": conf.get("CODEC") or "speedhq",
                    "rtp_dest": conf.get("RTP_DEST", "") if conf.get("CODEC") == "rtp" else "",
                    "srt_url": srt_shown(conf.get("SRT_URL", "")) if conf.get("CODEC") == "srt" else ""})
    rec = recording()
    drive = rec["drive"]
    recording_info = {
        "enabled": rec["on"], "available": rec["encoder"], "state": rec["state"],
        "drive": {"model": drive.get("model", ""), "label": drive.get("label", ""), "filesystem": drive.get("type", ""),
                  "size": int(drive.get("size") or 0), "free": rec["free"]} if drive else None,
        "inputs": [{k: i[k] for k in ("slot", "name", "record", "state", "file", "bytes", "seconds")}
                   for i in rec["inputs"]]}
    return {"api_version": API_VERSION,
            "device": {"name": device_name(), "ndi_name": ndi_host_name(), "serial": SERIAL, "model": MODEL,
                       "version": version(), "ip": live_network()["address"], "health": hl, "power": hw,
                       "network": TRAFFIC.text(), "metrics": metrics(), "update": update_state()},
            "outputs": outs, "inputs": ins, "sources": visible_sources(), "recording": recording_info,
            "mixer": mixer_state()}


def api_post(path, data):
    """(code, result) for POST /api/v1/..."""
    m = re.match(r"^/api/v1/outputs/(\d+)/source$", path)
    if m:
        n = int(m.group(1))
        if n not in [o["n"] for o in outputs()]:
            return 404, {"error": "unknown output"}
        with guard_lock():
            # Fields left out keep their value - from the verified settings, never a damaged file.
            base = read_env(guard_base(ENV_FILE))
            stream = str(data.get("stream", out_setting(base, n, "STREAM"))).strip()
            source_ip = str(data.get("source_ip", out_setting(base, n, "SOURCE_IP"))).strip()
            backup = str(data.get("backup", out_setting(base, n, "BACKUP_STREAM"))).strip()
            err = check_stream(stream) or check_stream(backup, backup=True)
            if err:
                return 400, {"error": err}
            if source_ip:
                try:
                    source_ip = str(ipaddress.IPv4Address(source_ip))
                except ValueError:
                    return 400, {"error": "source_ip must be an IPv4 address or empty"}
            err = port_clash(base, n, stream, source_ip)
            if err:
                return 400, {"error": err}
            keys = {"PINDI_OUT%d_STREAM" % n: "" if stream == default_out_stream(n) else stream,
                    "PINDI_OUT%d_SOURCE_IP" % n: source_ip, "PINDI_OUT%d_BACKUP_STREAM" % n: backup}
            if n == 1:
                keys.update({"PINDI_STREAM": "", "PINDI_SOURCE_IP": ""})
            write_env(keys)
        write_switch(n, keys["PINDI_OUT%d_STREAM" % n], source_ip, backup)
        log("api: output %d -> %s from %s" % (n, srt_shown(stream) or default_out_stream(n), source_ip or "any"))
        return 200, {"ok": True, "output": n, "stream": stream or default_out_stream(n), "source_ip": source_ip,
                     "backup": backup}
    if path == "/api/v1/mixer":
        code, result = mixer_apply(data)
        if code == 200:
            log("api: mixer program %d, preview %d, overlay %s" % (result["program"], result["preview"],
                                                                     "on" if result["overlay"] else "off"))
        return code, result
    if path == "/api/v1/identify":
        try:
            n = int(data.get("output", 0))
        except (TypeError, ValueError):
            return 400, {"error": "output must be a number (0 = all)"}
        kind, msg = act_identify({"n": str(n)})
        return (200 if kind == "ok" else 404), {"ok": kind == "ok", "message": msg}
    if path == "/api/v1/restart":
        later(0.5, restart_media)
        return 200, {"ok": True}
    if path == "/api/v1/reboot":
        log("api: reboot requested")
        later(1, run, "systemctl", "reboot")
        return 200, {"ok": True}
    if path == "/api/v1/shutdown":
        log("api: shutdown requested")
        later(1, run, "systemctl", "poweroff")
        return 200, {"ok": True}
    if path == "/api/v1/update":
        kind, msg = act_update(data)
        return (200 if kind == "ok" else 409 if update_state() == "running" else 400), {"ok": kind == "ok",
                                                                                        "message": msg}
    return 404, {"error": "unknown endpoint"}


def act_api_token():
    for f in (API_TOKEN_FILE, API_TOKEN_NOTE):
        try:
            os.remove(f)
        except OSError:
            pass
    api_token()
    log("api: new token generated")
    return ("ok", "A new API token was generated; the old one no longer works.")


def act_identify(form):
    """Big "Output n / device name / IP" on that screen (0 = all) for 15 s."""
    try:
        n = int(form.get("n", "0"))
    except ValueError:
        n = 0
    outs = {o["n"]: o for o in outputs()}
    if n and n not in outs:
        return ("err", "Unknown output.")
    lines = ["Output %d" % n if n else device_name(), device_name() if n else "",
             "IP %s" % (live_network()["address"] or "-"),
             "%s · serial %s" % (outs[n]["connector"], SERIAL) if n else "Serial %s" % SERIAL]
    text = "\n".join(l for l in lines if l)
    write_atomic(CTL_DIR + "/identify", "%d\n%s\n" % (n, text))
    return ("ok", "%s shows its name for 15 seconds." % ("Output %d" % n if n else "Every output"))


SYSCTL_FILE = "/etc/sysctl.d/90-pindi-ndi.conf"
NET_BUFFERS = ("net.core.wmem_default = 4194304\nnet.core.rmem_default = 4194304\n"
               "net.core.wmem_max = 8388608\nnet.core.rmem_max = 8388608\n")


def set_net_buffers(large):
    """NDI sends each video frame as a burst of UDP packets per receiver; the kernel's 208 KB default
    socket buffer overflows with two receivers at 1080p and the packets are dropped. Large buffers
    (the default, PINDI_NET_BUFFERS unset) avoid that; off restores the system's own sizes."""
    if large:
        write_atomic(SYSCTL_FILE, "# Written by the PiNDI web interface (Device settings).\n" + NET_BUFFERS)
    else:
        try:
            os.remove(SYSCTL_FILE)
        except FileNotFoundError:
            pass
        for k in ("wmem_default", "rmem_default", "wmem_max", "rmem_max"):
            with open("/proc/sys/net/core/" + k, "w") as f:
                f.write("212992\n")
    run("sysctl", "-q", "--system")


def restart_media():
    run("systemctl", "restart", "pindi.service", "pindi-sender.service")
    restart_recorder()


def hostname_for(name):
    """A valid host name from a free-form device name ("Lobby left" -> "Lobby-left")."""
    h = re.sub(r"[^A-Za-z0-9-]+", "-", name).strip("-")[:63].strip("-")
    return h or "PiNDI"


def act_device(form):
    name = form.get("name", "").strip()
    if not name or len(name) > 63 or not valid_name(name) or any(c in name for c in "()\\\""):
        return ("err", "Enter a device name of up to 63 characters, without brackets or quotes.")
    lists = {}
    for key in ("discovery", "recv_groups", "send_groups"):
        items = [s for s in re.split(r"[\s,;]+", form.get(key, "").strip()) if s]
        for s in items:
            if not re.match(r"^[A-Za-z0-9][A-Za-z0-9._:-]{0,252}$", s):
                return ("err", "%s is not a valid %s." % (s, "server address" if key == "discovery" else "group name"))
        lists[key] = ",".join(items)
    tz = form.get("timezone", "")
    if tz and tz not in timezones():
        return ("err", "Unknown time zone.")
    reboot_at = form.get("reboot_at", "")
    if reboot_at and not re.match(r"^([01]\d|2[0-3]):[0-5]\d$", reboot_at):
        return ("err", "The daily reboot time must look like 04:30.")
    os_update_at = form.get("os_update_at", "")
    if os_update_at and not re.match(r"^([01]\d|2[0-3]):[0-5]\d$", os_update_at):
        return ("err", "The OS update time must look like 03:30.")
    transport = form.get("transport", "tcp")
    if transport not in dict(TRANSPORTS):
        return ("err", "Unknown NDI transport.")
    current = ndi_settings()
    vendor_name = form.get("vendor_name", current["vendor_name"]).strip()
    vendor_id = form.get("vendor_id", current["vendor_id"]).strip()
    if len(vendor_name) > 200 or len(vendor_id) > 200 or not valid_name(vendor_name) or not valid_name(vendor_id):
        return ("err", "Invalid NDI licence vendor name or ID.")
    if vendor_id and not vendor_name:
        return ("err", "Enter the vendor name that came with the NDI licence ID.")

    # Everything is valid: apply. Video restarts only if something it uses changed.
    media_keys = ("PINDI_SPLASH_INFO", "PINDI_FRAME_TIMEOUT_MS", "PINDI_NET_BUFFERS")
    env = read_env()
    before = (ndi_settings(), [env.get(k, "") for k in media_keys])
    host = hostname_for(name)
    try:
        renamed = set_hostname(host)
    except RuntimeError as e:
        return ("err", "Could not set the host name: %s" % e)
    # A name that is a valid host name is used as is (NDI shows it in capitals, as usual); anything
    # else ("Lobby left") also becomes the NDI machine name, so sources show it exactly as typed.
    write_ndi_settings(lists["discovery"], lists["send_groups"], lists["recv_groups"],
                       "" if name == host else name, transport, vendor_name, vendor_id)
    if tz and tz != current_timezone():
        run("timedatectl", "set-timezone", tz)
        log("time zone: %s" % tz)
    set_reboot_time(reboot_at)
    set_os_update_time(os_update_at)
    write_env({"PINDI_SPLASH_INFO": "" if form.get("splash_info") == "1" else "0",
               "PINDI_FRAME_TIMEOUT_MS": "10000" if form.get("frame_timeout") == "1" else "",
               "PINDI_NET_BUFFERS": "" if form.get("net_buffers") == "1" else "0"})
    if env.get("PINDI_NET_BUFFERS", "") != read_env().get("PINDI_NET_BUFFERS", ""):
        set_net_buffers(form.get("net_buffers") == "1")
    env = read_env()
    restart = renamed or before != (ndi_settings(), [env.get(k, "") for k in media_keys])
    log("device settings: name=%s host=%s discovery=%s recv=%s send=%s transport=%s buffers=%s" % (
        name, host, lists["discovery"] or "-", lists["recv_groups"] or "-", lists["send_groups"] or "-", transport,
        "large" if form.get("net_buffers") == "1" else "system"))
    if not restart:
        return ("ok", "Device settings saved.")

    def apply():
        if renamed:
            run("systemctl", "restart", "avahi-daemon.service")
            ensure_cert()  # the device's own certificate names the new host name
        restart_media()
    later(0.5, apply)
    return ("ok", "Device settings saved. Video and outgoing streams are restarting.")


BACKUP_FORMAT = "pindi-backup-1"


def backup_json():
    return json.dumps({"format": BACKUP_FORMAT, "version": version(), "serial": SERIAL,
                       "created": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "device_name": device_name(),
                       "settings": {k: v for k, v in read_env().items() if k.startswith("PINDI_")},
                       "ndi": read_ndi_config(), "network": read_text(NETWORK_FILE),
                       "cec_remote": read_text(CEC_REMOTE_FILE),
                       "timezone": current_timezone(), "reboot_at": reboot_time(),
                       "os_update_at": os_update_time()}, indent=2) + "\n"


def act_restore(form):
    try:
        data = json.loads(form.get("backup", ""))
        assert isinstance(data, dict) and data.get("format") == BACKUP_FORMAT
        settings, ndi, network = data["settings"], data.get("ndi", {}), data.get("network", "")
        assert isinstance(settings, dict) and isinstance(ndi, dict) and isinstance(network, str)
    except (ValueError, KeyError, AssertionError):
        return ("err", "That is not a PiNDI settings backup.")
    for k, v in settings.items():
        if not re.match(r"^PINDI_[A-Z0-9_]+$", str(k)) or not isinstance(v, str) or not valid_name(v):
            return ("err", "The backup contains an invalid setting (%s)." % k)
    if network and not network.startswith("# Written by the PiNDI web interface."):
        return ("err", "The backup contains network settings that were not written by PiNDI.")
    remote_text = data.get("cec_remote", "")  # older backups have none: the remote's buttons are cleared
    remote = read_cec_remote(remote_text) if isinstance(remote_text, str) else None
    if remote is None or check_cec_remote(remote):
        return ("err", "The backup contains invalid remote-control buttons.")
    # A backup from another unit is a template: its name and network settings would clash with that
    # unit (same IP, same NDI names), so this device keeps its own.
    other = str(data.get("serial", "")) != SERIAL
    if other:
        network = ""
        ndi = json.loads(json.dumps(ndi))  # copy
        mine = ndi_settings()["machinename"]
        sec = ndi.setdefault("ndi", {})
        if mine:
            sec["machinename"] = mine
        else:
            sec.pop("machinename", None)
    # Replace every PINDI_ setting with the backup's: those to remove come from the same verified baseline
    # write_env() starts from (not a possibly damaged file).
    with guard_lock():
        current = {k: "" for k in read_env(guard_base(ENV_FILE)) if k.startswith("PINDI_")}
        current.update(settings)
        write_env(current)
    write_ndi_config(ndi)
    write_cec_remote(remote)
    name = "" if other else str(data.get("device_name", "")).strip()
    if name and valid_name(name):
        try:
            if set_hostname(hostname_for(name)):
                later(0.3, run, "systemctl", "restart", "avahi-daemon.service")
        except RuntimeError:
            pass
    tz = str(data.get("timezone", ""))
    if tz and tz in timezones() and tz != current_timezone():
        run("timedatectl", "set-timezone", tz)
    reboot_at = str(data.get("reboot_at", ""))
    if re.match(r"^(([01]\d|2[0-3]):[0-5]\d)?$", reboot_at):
        set_reboot_time(reboot_at)
    os_update_at = str(data.get("os_update_at", ""))
    if re.match(r"^(([01]\d|2[0-3]):[0-5]\d)?$", os_update_at):
        set_os_update_time(os_update_at)
    later(0.5, restart_media)
    log("settings restored from backup of %s (%s)" % (data.get("serial", "?"), data.get("created", "?")))
    if network and network != read_text(NETWORK_FILE):
        NET.apply(network, "restored settings")
        return ("warn", "Settings restored. The network settings changed as well: open the device at its "
                        "(new) address within %d seconds and press Keep." % ROLLBACK_SECONDS)
    if other:
        return ("ok", "Settings from device %s applied. This device kept its own name and network settings. "
                      "Video and outgoing streams are restarting." % data.get("serial", "?"))
    return ("ok", "Settings restored. Video and outgoing streams are restarting.")


def act_reset():
    defaults = read_text(ENV_DEFAULTS)
    if not defaults:
        return ("err", "The default settings file %s is missing - run install.sh again." % ENV_DEFAULTS)
    with guard_lock():
        write_atomic(ENV_FILE, defaults)
        if not guard_save(ENV_FILE, defaults.encode("utf-8")):
            raise GuardError("The default settings were not stored correctly on the memory card (they did not read "
                             "back as written); nothing else was reset. Try again; if it keeps happening, replace "
                             "the card.")
    for path in (NDI_CONFIG, CEC_REMOTE_FILE):
        try:
            os.remove(path)
        except OSError:
            pass
    log("settings reset to defaults")
    later(0.5, restart_media)
    return ("ok", "All PiNDI settings are back to the defaults (network settings and passwords kept).")


LOG_UNITS = ("pindi", "pindi-sender", "pindi-web", "pindi-webd", "pindi-netlog", "pindi-recorder", "pindi-guard",
             "pindi-update", "pindi-os-update", "systemd-networkd")
LOG_MAX_LINES = 20000


def journal(lines, boot="0", kernel=False, mono=False, only_kernel=False):
    """PiNDI's log of one boot (0 = this one, -1 the one before, or a boot ID): its services' own lines, systemd's
    about them (started, failed...), the USB drive script and the wired network; with kernel, the kernel's too (links,
    USB devices, under-voltage). The journal is kept on the card, so earlier boots are there after a power cut.
    Matches of one field are ORed, groups (+) too: -u and -k together would be ANDed."""
    units = ["%s.service" % u for u in LOG_UNITS]
    if only_kernel:
        matches = ["_TRANSPORT=kernel"]
    else:
        matches = (["_SYSTEMD_UNIT=" + u for u in units] + ["+"] + ["UNIT=" + u for u in units] +
                   ["+", "SYSLOG_IDENTIFIER=pindi-usb"] + (["+", "_TRANSPORT=kernel"] if kernel else []))
    cmd = ["journalctl", "--no-pager", "-q", "-o", "short-monotonic" if mono else "short-iso", "-b", str(boot),
           "-n", str(lines or LOG_MAX_LINES)]
    return run(*cmd, *matches).stdout


def boots(limit=10):
    """The boots in the journal, newest first: {"id", "index", "first", "last"} (times in seconds since 1970)."""
    try:
        data = json.loads(run("journalctl", "--list-boots", "--no-pager", "-q", "-o", "json").stdout or "[]")
    except ValueError:
        data = []
    out = [{"id": b.get("boot_id", ""), "index": int(b.get("index", 0)), "first": b.get("first_entry", 0) / 1e6,
            "last": b.get("last_entry", 0) / 1e6} for b in data if re.match(r"^[0-9a-f]{32}$", b.get("boot_id", ""))]
    return sorted(out, key=lambda b: -b["index"])[:limit]


_CLEAN_END = ("Journal stopped", "Shutting down.", "shutdown.target", "reboot.target", "poweroff.target",
              "System Power Off", "System Reboot")


def boot_end(boot_id):
    """How a boot ended, from its last log lines: (clean shutdown?, uptime at its last entry in s, last line)."""
    lines = run("journalctl", "--no-pager", "-q", "-o", "json", "-b", boot_id, "-n", "80").stdout.splitlines()
    clean, mono, last = False, 0, ""
    for line in lines:
        try:
            e = json.loads(line)
        except ValueError:
            continue
        msg = e.get("MESSAGE", "")
        msg = msg if isinstance(msg, str) else ""
        # The system's own shutdown only: a user's systemd (an SSH session ending) also reaches shutdown.target.
        system = e.get("_PID") == "1" or e.get("SYSLOG_IDENTIFIER") == "systemd-journald"
        clean |= system and any(m in msg for m in _CLEAN_END)
        mono = max(mono, int(e.get("__MONOTONIC_TIMESTAMP", 0) or 0) / 1e6)
        last = "%s: %s" % (e.get("SYSLOG_IDENTIFIER", "?"), msg)
    return clean, mono, last


def boot_label(b):
    when = time.strftime("%Y-%m-%d %H:%M", time.localtime(b["first"]))
    span = duration(max(0, b["last"] - b["first"]))
    if b["index"] == 0:
        return "This boot (since %s, %s)" % (when, span)
    return "%s: %s, %s" % ("Previous boot" if b["index"] == -1 else "%d boots ago" % -b["index"], when, span)


def boot_end_text(b):
    """(how the boot ended, as words; False if it didn't end cleanly)."""
    if b["index"] == 0:
        return "still running", True
    clean, mono, _last = boot_end(b["id"])
    return ("shut down or restarted after %s" % duration(mono) if clean else
            "power lost (or the device hung) after %s: no shutdown in the log; its last entry is at %s" %
            (duration(mono), time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(b["last"])))), clean


def diagnostics_text(wifi):
    out = ["PiNDI diagnostics", "=" * 60]
    hl, hw = health()
    out += ["Created: %s" % time.strftime("%Y-%m-%d %H:%M:%S %z"), "Version: %s" % version(),
            "Model: %s" % MODEL, "Serial: %s" % SERIAL, "Device name: %s" % device_name(),
            "Kernel: %s" % " ".join(os.uname()), "NDI: %s" % (read_text(RUN_DIR + "/ndi").replace("\n", " ")),
            "Health: %s" % hl, "Power/cooling: %s" % hw, "Throttled: 0x%x" % throttled(),
            "Network traffic: %s" % TRAFFIC.text(), ""]
    # Diagnostics get sent to others: no NDI licence (vendor ID) in them. The API token and passwords are
    # never in these files.
    ndi_cfg = re.sub(r'("id"\s*:\s*")[^"]*"', r'\1(removed)"', read_text(NDI_CONFIG))
    out += ["---- NDI config", ndi_cfg.rstrip() or "(empty)", ""]
    for title, path in (("Settings (%s)" % ENV_FILE, ENV_FILE),
                        ("Network", NETWORK_FILE), ("Outputs", RUN_DIR + "/outputs"),
                        ("Visible NDI sources", RUN_DIR + "/sources")):
        out += ["---- " + title, read_text(path).rstrip() or "(empty)", ""]
    try:
        for name in sorted(os.listdir(RUN_DIR)):
            if name.endswith((".status", ".latency", ".modes", ".rec")):
                out += ["---- " + name, read_text(os.path.join(RUN_DIR, name)).rstrip(), ""]
    except OSError:
        pass
    out += ["---- Wi-Fi", "%s; network %s, country %s, %s" % (
        re.sub(r"<[^>]+>", "", html.unescape(wifi_state_text())), wifi["ssid"] or "-", wifi["country"] or "-",
        "password set" if wifi["psk"] else "no password"), ""]
    rec = recording()
    out += ["---- Recording", "%s; drive: %s" % (rec["state"], rec["drive_text"])] + [
        "%s: %s" % (i["name"], i["state"]) for i in rec["inputs"]] + [""]
    bs = boots(5)
    out += ["---- boots (newest first; the clock may be wrong without network time)"] + [
        "%s - %s" % (boot_label(b), boot_end_text(b)[0]) for b in bs] + [""]
    out += ["---- ip addr", run("ip", "addr").stdout, "---- ip neigh", run("ip", "neigh").stdout, "---- services",
            run("systemctl", "status", "--no-pager", "-n", "0", "pindi", "pindi-sender", "pindi-web", "pindi-netlog",
                "pindi-recorder").stdout,
            "---- log, this boot (last 2000 lines)", journal(2000), "---- kernel, this boot (last 300 lines)",
            journal(300, only_kernel=True)]
    prev = [b for b in bs if b["index"] == -1]
    if prev:
        out += ["---- log, previous boot (last 2000 lines)", journal(2000, boot=prev[0]["id"]),
                "---- kernel, previous boot (last 300 lines)", journal(300, boot=prev[0]["id"], only_kernel=True)]
    # SRT addresses in the settings (and in log lines of older versions) may hold their passphrase.
    return re.sub(r"(passphrase=)[^&\s\"']*", r"\1(removed)", "\n".join(out), flags=re.I)


UPDATE_DIR = "/var/lib/pindi/update"
UPDATE_LOG = "/var/log/pindi-update.log"
UPDATE_UNIT = "pindi-update"
UPDATE_MAX = 32 * 1024 * 1024
UPDATE_NEEDS = ("install.sh", "player/main.c", "pindi-sender.c", "pindi-web.py", "VERSION")
UPDATE_KEY = "/usr/share/pindi/update-key.pub"  # installed from update-key.pub; make-update.sh signs with its pair
UPDATE_MEMBERS = 1000  # files and folders in a package (PiNDI 1.9 and earlier: 200)
UPDATE_UNPACKED_MAX = 96 * 1024 * 1024


def unpack_update(pkg, dest):
    """Extract an update archive: regular files and folders only, nothing outside dest, bounded in count and
    size. Done by hand (not extractall) so it is the same on every Python version. Returns the package folder."""
    total = 0
    with tarfile.open(pkg, "r:gz") as t:
        members = []
        for m in t:
            members.append(m)
            if len(members) > UPDATE_MEMBERS:
                raise ValueError("more than %d files" % UPDATE_MEMBERS)
            parts = m.name.replace("\\", "/").split("/")
            if m.name.startswith("/") or ".." in parts or (not m.name.strip("./") and not m.isdir()):
                raise ValueError("unsafe path %r" % m.name)
            if not (m.isfile() or m.isdir()):
                raise ValueError("%s is not a plain file" % m.name)
            total += m.size
            if total > UPDATE_UNPACKED_MAX:
                raise ValueError("more than %d MB unpacked" % (UPDATE_UNPACKED_MAX >> 20))
        for m in members:
            path = os.path.join(dest, *[p for p in m.name.split("/") if p not in ("", ".")])
            if m.isdir():
                os.makedirs(path, mode=0o700, exist_ok=True)
                continue
            os.makedirs(os.path.dirname(path), mode=0o700, exist_ok=True)
            with t.extractfile(m) as f, open(path, "wb") as out:
                shutil.copyfileobj(f, out)
    entries = os.listdir(dest)
    if len(entries) == 1 and os.path.isdir(os.path.join(dest, entries[0])):
        return os.path.join(dest, entries[0])  # packaged inside one folder
    return dest


def verify_update(src):
    """"" if src is a package signed with this device's update key, else why not. SHA256SUMS lists every file
    with its hash; SHA256SUMS.sig is its Ed25519 signature."""
    if not os.path.exists(UPDATE_KEY):
        return "this device has no update key (%s); run install.sh again" % UPDATE_KEY
    sums, sig = os.path.join(src, "SHA256SUMS"), os.path.join(src, "SHA256SUMS.sig")
    if not (os.path.isfile(sums) and os.path.isfile(sig)):
        return "the package is not signed (make it with make-update.sh)"
    r = run("openssl", "pkeyutl", "-verify", "-pubin", "-inkey", UPDATE_KEY, "-rawin", "-in", sums, "-sigfile", sig)
    if r.returncode:
        return "its signature is not valid for this device's update key"
    listed = {}
    for line in read_text(sums).splitlines():
        m = re.match(r"^([0-9a-f]{64}) [ *](.+)$", line)
        if not m:
            return "SHA256SUMS is malformed"
        listed[os.path.normpath(m.group(2))] = m.group(1)
    found = set()
    for root, _dirs, files in os.walk(src):
        for name in files:
            rel = os.path.relpath(os.path.join(root, name), src)
            if rel not in ("SHA256SUMS", "SHA256SUMS.sig"):
                found.add(rel)
    if found != set(listed):
        return "its files do not match the signed list (%s)" % ", ".join(sorted(found ^ set(listed))[:5])
    for rel, digest in listed.items():
        h = hashlib.sha256()
        with open(os.path.join(src, rel), "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
        if h.hexdigest() != digest:
            return "%s was changed after signing" % rel
    return ""


def version_key(v):
    """"1.10.2" > "1.9" (numbers compared as numbers)."""
    return [(0, int(p), "") if p.isdigit() else (1, 0, p) for p in re.split(r"[.+~-]", v)]


def update_state():
    """"running", "failed", "done" (rebooting) or "" (no update since the last boot)."""
    active = run("systemctl", "show", "-p", "ActiveState", "--value", UPDATE_UNIT + ".service").stdout.strip()
    if active in ("activating", "active", "reloading", "deactivating"):
        return "running"
    try:
        boot = time.time() - float(read_text("/proc/uptime").split()[0])
        if os.path.getmtime(UPDATE_LOG) < boot:
            return ""
    except (OSError, ValueError, IndexError):
        return ""
    text = read_text(UPDATE_LOG)
    if "PINDI-UPDATE-FAILED" in text:
        return "failed"
    return "done" if "Update installed" in text else ""


def act_update(form):
    if update_state() == "running":
        return ("err", "An update is already running.")
    data = form.get("package", "")
    if "," in data[:100]:
        data = data.split(",", 1)[1]  # data: URL from the browser
    try:
        blob = base64.b64decode(data, validate=True)
    except ValueError:
        return ("err", "Choose an update package (.tar.gz) first.")
    if not blob or len(blob) > UPDATE_MAX:
        return ("err", "Choose an update package (.tar.gz, at most 32 MB).")
    shutil.rmtree(UPDATE_DIR, ignore_errors=True)
    os.makedirs(UPDATE_DIR, mode=0o700)
    pkg = UPDATE_DIR + ".tar.gz"
    with open(pkg, "wb") as f:
        f.write(blob)
    try:
        src = unpack_update(pkg, UPDATE_DIR)
    except (tarfile.TarError, OSError, ValueError, EOFError) as e:
        shutil.rmtree(UPDATE_DIR, ignore_errors=True)
        return ("err", "That is not a valid update package: %s" % e)
    finally:
        os.remove(pkg)
    problem = verify_update(src)
    if not problem:
        missing = [n for n in UPDATE_NEEDS if not os.path.isfile(os.path.join(src, n))]
        problem = "not a PiNDI update package (missing %s)" % ", ".join(missing) if missing else ""
    new_version = read_text(os.path.join(src, "VERSION")).strip()
    if not problem and not re.match(r"^[0-9][0-9A-Za-z.+~-]{0,31}$", new_version):
        problem = "its VERSION is not a version number"
    current = version().split()[0]
    if not problem and current[:1].isdigit() and version_key(new_version) < version_key(current) and \
            form.get("downgrade") != "1":
        problem = ("it is PiNDI %s, older than the installed %s. Tick \"Allow an older version\" to install "
                   "it anyway" % (new_version, version().split()[0]))
    if problem:
        shutil.rmtree(UPDATE_DIR, ignore_errors=True)
        log("software update refused: %s" % problem)
        return ("err", "Update refused: %s." % problem)
    # A separate unit: it keeps running while this web interface is replaced, and reboots when done.
    # The versions and folder are arguments, never part of the script text.
    script = ('echo "PiNDI update $1 -> $2, $(date)"; if cd "$3" && bash install.sh --accept-ndi-license '
              '--skip-upgrade --offline --no-reboot; then echo "Update installed, rebooting."; sleep 3; '
              'systemctl reboot; else echo "PINDI-UPDATE-FAILED"; exit 1; fi')
    run("systemctl", "reset-failed", UPDATE_UNIT + ".service")
    try:
        os.remove(UPDATE_LOG)  # file: output doesn't truncate
    except OSError:
        pass
    r = run("systemd-run", "--unit", UPDATE_UNIT, "--collect", "--property", "StandardOutput=file:" + UPDATE_LOG,
            "--property", "StandardError=file:" + UPDATE_LOG, "/bin/bash", "-c", script, "pindi-update",
            version().split()[0], new_version, src)
    if r.returncode:
        return ("err", "Could not start the update: %s" % (r.stderr.strip() or r.stdout.strip()))
    log("software update to %s started" % new_version)
    return ("ok", "Installing PiNDI %s. The device reboots when it is done (about 2 minutes); the log is "
                  "below." % new_version)


def update_page(session):
    state = update_state()
    text = {"running": "Installing&hellip; do not switch the device off.",
            "failed": "The update failed; the previous version is still running. See the log.",
            "done": "Installed. The device is rebooting.", "": "No update has run since the last reboot."}
    body = ('<section class="card"><nav class="top"><a href="/">&larr; Back</a></nav><h2>Software update</h2>'
            '<p><span data-k="update_state" class="state">%s</span></p><pre class="log" id="update-log">%s</pre>'
            '</section>' % (text[state], esc(read_text(UPDATE_LOG)[-20000:])))
    return page("Update", body, session["user"], session["csrf"])


def os_update_page(session):
    body = ('<section class="card"><nav class="top"><a href="/">&larr; Back</a></nav><h2>OS update log</h2>'
            '<p>%s</p><pre class="log">%s</pre></section>' %
            (os_update_text(), esc(read_text(OS_UPDATE_LOG)[-20000:] or "No OS update has run from this device.")))
    return page("OS updates", body, session["user"], session["csrf"])


LOG_LINES = [("400", "Last 400 lines"), ("2000", "Last 2000 lines"), ("all", "Everything (up to %d lines)" %
                                                                         LOG_MAX_LINES)]


def logs_page(session, query):
    q = {k: v[-1] for k, v in query.items() if v}
    bs = boots()
    sel = next((b for b in bs if b["id"] == q.get("boot")), bs[0] if bs else None)
    lines = q.get("lines") if q.get("lines") in dict(LOG_LINES) else "400"
    kernel, mono = q.get("kernel") == "1", q.get("mono") == "1"
    text = journal(0 if lines == "all" else int(lines), boot=sel["id"] if sel else "0", kernel=kernel, mono=mono)
    info = ""
    if sel:
        ended, clean = boot_end_text(sel)
        info = ('<dl><dt>Boot</dt><dd>%s</dd><dt>Ended</dt><dd%s>%s</dd></dl>' % (
            esc(boot_label(sel)), "" if clean else ' class="warn"', esc(ended)))
    body = (
        '<section class="card"><nav class="top"><a href="/">&larr; Back</a><a href="/diagnostics">Download '
        'diagnostics</a></nav><h2>Log</h2>'
        '<form method="get" action="/logs"><div class="row"><div><label>Boot</label><select name="boot">%s</select>'
        '</div><div><label>Show</label><select name="lines">%s</select></div></div>'
        '<label class="check"><input type="checkbox" name="kernel" value="1"%s> Kernel messages too <span '
        'class="hint">(network links, USB devices, power)</span></label>'
        '<label class="check"><input type="checkbox" name="mono" value="1"%s> Times since the boot <span '
        'class="hint">(instead of the clock)</span></label><button>Show</button></form>%s'
        '<p class="hint">The log is kept on the memory card, so earlier boots are here after a power cut (at most '
        'the last 10 s before it are lost). Without network time the clock starts where it stopped, so after a power '
        'cut the times can be behind: the times since the boot are always right. The network log '
        '(<code>pindi-netlog</code>) has the links, addresses, other devices heard and address conflicts.</p>'
        '<pre class="log">%s</pre></section>' % (
            "".join('<option value="%s"%s>%s</option>' % (b["id"], " selected" if b is sel else "",
                                                          esc(boot_label(b))) for b in bs),
            "".join('<option value="%s"%s>%s</option>' % (v, " selected" if v == lines else "", t)
                    for v, t in LOG_LINES),
            " checked" if kernel else "", " checked" if mono else "", info, esc(text) or "(no entries)"))
    return page("Log", body, session["user"], session["csrf"])


# ---------------------------------------------------------------- HTTPS certificate

TLS_CERT, TLS_KEY = TLS_DIR + "/cert.pem", TLS_DIR + "/key.pem"
TLS_SELF = TLS_DIR + "/self-signed"  # while the certificate is the device's own: the names it was made for
TLS_UPLOADED = TLS_DIR + "/uploaded"  # while it is one uploaded in Device settings (install.sh keeps it)
OS_UPDATE_OVERDUE_DAYS = 30


def tls_names():
    """What the device is reached as: host name, <name>.local and every current IPv4 address."""
    host = socket.gethostname()
    ifaces = set(ether_interfaces() + wifi_interfaces())
    ips = set()
    for line in run("ip", "-4", "-o", "addr", "show", "scope", "global").stdout.splitlines():
        parts = line.split()
        if len(parts) >= 4 and parts[1] in ifaces:
            ips.add(parts[3].split("/")[0])
    return ["DNS:%s" % host, "DNS:%s.local" % host] + ["IP:%s" % a for a in sorted(ips)]


def tls_permissions():
    """Key readable by the front end (it serves TLS), nobody else."""
    try:
        gid = grp.getgrnam(WEB_USER).gr_gid
    except KeyError:
        gid = 0
    os.makedirs(TLS_DIR, mode=0o750, exist_ok=True)
    os.chown(TLS_DIR, 0, gid)
    os.chmod(TLS_DIR, 0o750)
    for path, mode in ((TLS_KEY, 0o640), (TLS_CERT, 0o644)):
        if os.path.exists(path):
            os.chown(path, 0, gid)
            os.chmod(path, mode)


def ensure_cert():
    """Broker: the device's own certificate, made again when the device gets a host name or address it doesn't
    cover (so it keeps matching the address in the browser), with the same key. An address that is only missing
    is no reason: at boot the broker starts before the network has one, and Wi-Fi can be out of range. An
    uploaded certificate is left alone."""
    have = os.path.exists(TLS_CERT) and os.path.exists(TLS_KEY)
    if have and not os.path.exists(TLS_SELF):
        tls_permissions()
        return
    names = tls_names()
    if have and set(names) <= set(read_text(TLS_SELF).split()):
        tls_permissions()
        return
    os.makedirs(TLS_DIR, mode=0o750, exist_ok=True)
    fd, key = tempfile.mkstemp(prefix=".key.", dir=TLS_DIR)
    os.close(fd)
    cert = key + ".crt"
    # The key stays: clients that pin it (rather than the whole certificate) keep trusting the device.
    keyargs = ["-key", TLS_KEY] if have else ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
                                             "-keyout", key]
    try:
        r = run("openssl", "req", "-new", "-x509", *keyargs, "-days", "3650", "-subj", "/CN=%s" % socket.gethostname(),
                "-addext", "subjectAltName=" + ",".join(names), "-out", cert)
        if r.returncode:
            raise RuntimeError("cannot create the TLS certificate: %s" % r.stderr.strip())
        if not have:
            os.replace(key, TLS_KEY)
        os.replace(cert, TLS_CERT)
    finally:
        for f in (key, cert):
            if os.path.exists(f):
                os.remove(f)
    write_atomic(TLS_SELF, " ".join(names) + "\n")
    tls_permissions()
    log("tls: new self-signed certificate for %s" % ", ".join(n.split(":", 1)[1] for n in names))


def act_tls(form):
    """Use an uploaded certificate (PEM, may include the chain) and its unencrypted private key."""
    cert, key = form.get("cert", "").strip() + "\n", form.get("key", "").strip() + "\n"
    if "BEGIN CERTIFICATE" not in cert or "PRIVATE KEY" not in key:
        return ("err", "Paste the certificate (BEGIN CERTIFICATE...) and its private key (BEGIN ... PRIVATE KEY).")
    if "ENCRYPTED" in key:
        return ("err", "The private key is password-protected; export it without a password.")
    files = {}
    try:
        for name, text in (("crt", cert), ("key", key)):
            fd, files[name] = tempfile.mkstemp(prefix=".upload.", dir=TLS_DIR)
            with os.fdopen(fd, "w") as f:
                f.write(text)
        pub_c = run("openssl", "x509", "-in", files["crt"], "-noout", "-pubkey")
        pub_k = run("openssl", "pkey", "-in", files["key"], "-pubout", "-passin", "pass:")
        if pub_c.returncode or pub_k.returncode:
            return ("err", "That is not a valid PEM certificate and private key.")
        if pub_c.stdout.strip() != pub_k.stdout.strip():
            return ("err", "The private key does not belong to that certificate.")
        if run("openssl", "x509", "-in", files["crt"], "-noout", "-checkend", "0").returncode:
            return ("err", "That certificate has expired.")
        try:
            ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER).load_cert_chain(files["crt"], files["key"])
        except (ssl.SSLError, OSError) as e:
            return ("err", "The certificate can't be used: %s" % e)
        os.replace(files.pop("key"), TLS_KEY)
        os.replace(files.pop("crt"), TLS_CERT)
    finally:
        for f in files.values():
            os.remove(f)
    try:
        os.remove(TLS_SELF)
    except FileNotFoundError:
        pass
    write_atomic(TLS_UPLOADED, time.strftime("%Y-%m-%d %H:%M") + "\n")
    tls_permissions()
    log("tls: uploaded certificate in use")
    return ("ok", "Certificate installed. Reload the page; the browser now sees the new certificate.")


def act_tls_self():
    for f in (TLS_CERT, TLS_SELF, TLS_UPLOADED):
        try:
            os.remove(f)
        except FileNotFoundError:
            pass
    ensure_cert()
    return ("ok", "The device's own certificate is in use again (the browser warns about it once more).")


_cert_cache = {"mtime": None, "info": None}


def cert_info():
    """The certificate being served: kind, names, expiry, SHA-256 fingerprint and public-key pin."""
    try:
        mtime = os.path.getmtime(TLS_CERT)
    except OSError:
        return None
    if _cert_cache["mtime"] == mtime:
        return _cert_cache["info"]
    pem = read_text(TLS_CERT)
    try:
        der = ssl.PEM_cert_to_DER_cert(pem[:pem.index("-----END CERTIFICATE-----") + 25])
    except ValueError:
        return None
    fp = hashlib.sha256(der).hexdigest().upper()
    pub = subprocess.run(["openssl", "x509", "-in", TLS_CERT, "-noout", "-pubkey"], capture_output=True).stdout
    spki = subprocess.run(["openssl", "pkey", "-pubin", "-outform", "der"], input=pub, capture_output=True).stdout
    text = run("openssl", "x509", "-in", TLS_CERT, "-noout", "-enddate", "-ext", "subjectAltName").stdout
    end = re.search(r"notAfter=(.+)", text)
    names = re.findall(r"(?:DNS|IP Address):([^,\s]+)", text)
    info = {"self": os.path.exists(TLS_SELF), "names": names, "until": end.group(1).strip() if end else "?",
            "fingerprint": ":".join(fp[i:i + 2] for i in range(0, len(fp), 2)),
            "pin": base64.b64encode(hashlib.sha256(spki).digest()).decode() if spki else ""}
    _cert_cache.update(mtime=mtime, info=info)
    return info


def tls_context():
    """Front end: serve the broker's certificate, and pick up a new one when it changes."""
    for _ in range(60):  # the broker makes it at its first start
        if os.path.exists(TLS_CERT) and os.path.exists(TLS_KEY):
            break
        time.sleep(0.5)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(TLS_CERT, TLS_KEY)

    def reload():
        seen = (os.path.getmtime(TLS_CERT), os.path.getmtime(TLS_KEY))
        while True:
            time.sleep(10)
            try:
                now = (os.path.getmtime(TLS_CERT), os.path.getmtime(TLS_KEY))
                if now != seen:
                    ctx.load_cert_chain(TLS_CERT, TLS_KEY)  # new connections get it
                    seen = now
                    log("tls: certificate reloaded")
            except (OSError, ssl.SSLError):
                pass  # being replaced: next round
    threading.Thread(target=reload, daemon=True).start()
    return ctx


def last_package_update():
    """When packages last changed (OS update, install.sh's upgrade, apt by hand)."""
    try:
        return os.path.getmtime("/var/lib/dpkg/status")
    except OSError:
        return 0


def os_update_overdue():
    return time.time() - last_package_update() > OS_UPDATE_OVERDUE_DAYS * 86400


# ---------------------------------------------------------------- network log (--netlog)

# pindi-netlog.service: the network as this device saw it, in the journal. The journal is kept on the card (synced
# every 10 s), so after a show, even one ended by pulling the plug, the log tells why a device could not be
# reached. Logged when it changes: each wired link (speed, duplex), the addresses, the NDI sources found. From ARP,
# listened to on the cable: the other devices and the subnets they use, and any other device using this device's
# address (a probe for it, as RFC 5227 does, is sent now and then: the only traffic of its own). Every 5 minutes a
# line says the device is still running, so the log shows about when the power went.
ETH_P_ARP = 0x0806
NETLOG_POLL = 5  # links, addresses, NDI sources: checked this often (s)
NETLOG_PROBE = 60  # this device's address probed for others using it
NETLOG_ALIVE = 300
NETLOG_HOSTS_MAX = 1024


def mac_text(b):
    return ":".join("%02x" % x for x in b)


def link_text(name):
    """eth0's link as words: what someone at the switch would want to know."""
    base = "/sys/class/net/" + name
    if not int(read_text(base + "/flags", "0").strip() or "0", 16) & 1:
        return "switched off"
    if read_text(base + "/carrier").strip() != "1":
        return "no link (no cable, the other end is off, or the two ends can't agree on a speed)"
    speed, duplex = read_text(base + "/speed").strip(), read_text(base + "/duplex").strip()
    return "link up%s%s" % (", %s Mbit/s" % speed if speed and speed != "-1" else "",
                            " %s duplex" % duplex if duplex and duplex != "unknown" else "")


def eee_text(name):
    """Energy Efficient Ethernet on the link (some switches and PHYs drop traffic with it), "" if unknown."""
    m = re.search(r"EEE status:\s*(.+)", run("/usr/sbin/ethtool", "--show-eee", name).stdout
                  if os.path.exists("/usr/sbin/ethtool") else "")
    return "EEE %s" % m.group(1).strip() if m else ""


def iface_driver(name):
    try:
        return os.path.basename(os.readlink("/sys/class/net/%s/device/driver" % name))
    except OSError:
        return "?"


class NetLog:
    def __init__(self):
        self.links, self.link_up_at, self.addrs, self.sources = {}, {}, None, None
        self.carrier = {}  # iface -> the kernel's carrier_changes count at the last check
        self.rounds = {}  # iface -> {"asked": {ip}, "answered": {ip}, "t": time}: the last two-way check
        self.reach = {}  # iface -> its result as last logged
        self.hosts = {}  # (iface, ip) -> mac (bytes)
        self.new_hosts = []
        self.summary = {}  # iface -> text last logged
        self.warned = {}  # (what, key) -> time last logged
        self.no_dhcp = set()
        self.throttle = None

    def say(self, msg):
        log(msg)

    def once_per(self, key, seconds):
        """True if key was not logged in the last seconds (repeated warnings are kept down)."""
        now = time.monotonic()
        if now - self.warned.get(key, -1e9) < seconds:
            return False
        self.warned[key] = now
        return True

    def own(self):
        """{iface: (mac bytes, [IPv4Interface])} for the wired and Wi-Fi interfaces."""
        out = {}
        try:
            data = json.loads(run("ip", "-j", "-4", "addr").stdout or "[]")
        except ValueError:
            data = []
        addrs = {d.get("ifname"): [ipaddress.IPv4Interface("%s/%s" % (a["local"], a["prefixlen"]))
                                   for a in d.get("addr_info", []) if a.get("family") == "inet"] for d in data}
        for name in ether_interfaces() + wifi_interfaces():
            mac = read_text("/sys/class/net/%s/address" % name).strip()
            try:
                out[name] = (bytes.fromhex(mac.replace(":", "")), addrs.get(name, []))
            except ValueError:
                pass
        return out

    def check_links(self, own):
        now = time.monotonic()
        for name in own:
            if name in wifi_interfaces():
                continue
            text = link_text(name)
            # The kernel counts every link change: flaps between two checks (a link that came up at 10 Mbit/s and
            # went down again, a bad cable or switch port) are seen too.
            changes = int(read_text("/sys/class/net/%s/carrier_changes" % name, "0").strip() or 0)
            before = self.carrier.get(name)
            self.carrier[name] = changes
            seen = 1 if self.links.get(name) not in (None, text) else 0
            if before is not None and changes - before > seen:
                self.say("%s: the link went down and up again %d time%s in the last %d s (cable, switch port or "
                         "speed negotiation)" % (name, (changes - before - seen + 1) // 2,
                                                 "" if (changes - before - seen + 1) // 2 == 1 else "s", NETLOG_POLL))
            if self.links.get(name) != text:
                eee = eee_text(name) if text.startswith("link up") else ""
                self.say("%s: %s%s" % (name, text, " (%s)" % eee if eee else ""))
                self.links[name] = text
                self.link_up_at[name] = now if text.startswith("link up") else None
                self.no_dhcp.discard(name)
        gone = set(self.links) - set(own)
        for name in gone:
            self.say("%s: gone (the adapter was unplugged)" % name)
            self.links.pop(name, None)

    def check_addresses(self, own):
        cfg = read_network_config()
        addrs = {n: sorted(str(a) for a in v[1]) for n, v in own.items()}
        if addrs != self.addrs:
            how = "DHCP" if cfg["dhcp"] else "static %s/%s%s" % (
                cfg["address"], cfg["prefix"], ", gateway %s" % cfg["gateway"] if cfg["gateway"] else ", no gateway")
            self.say("addresses: %s (wired setting: %s)" % (
                "; ".join("%s %s" % (n, ", ".join(a) or "none") for n, a in sorted(addrs.items())), how))
            self.addrs = addrs
        if cfg["dhcp"]:  # a link without an address from DHCP: no DHCP server on this network?
            for name, up in self.link_up_at.items():
                if up and time.monotonic() - up > 30 and not addrs.get(name) and name not in self.no_dhcp:
                    self.say("%s: no address from DHCP after 30 s with the link up: is there a DHCP server on this "
                             "network? (Set a static address for a network without one.)" % name)
                    self.no_dhcp.add(name)

    def check_sources(self):
        srcs = {s["name"]: s["ip"] for s in visible_sources()}
        if self.sources is None:
            self.say("NDI sources found: %d%s" % (len(srcs), ": " + ", ".join(
                "%s (%s)" % (n, ip) for n, ip in sorted(srcs.items())) if srcs else ""))
        elif srcs != self.sources:
            added = ["+ %s (%s)" % (n, srcs[n]) for n in sorted(set(srcs) - set(self.sources))]
            removed = ["- %s" % n for n in sorted(set(self.sources) - set(srcs))]
            self.say("NDI sources: %s; %d now" % (", ".join(added + removed) or "addresses changed", len(srcs)))
        self.sources = srcs

    def arp(self, data, ifname, own):
        if len(data) < 42 or data[12:14] != b"\x08\x06" or data[14:20] != b"\x00\x01\x08\x00\x06\x04":
            return
        op = struct.unpack("!H", data[20:22])[0]
        sha, spa, tpa = data[22:28], ipaddress.IPv4Address(data[28:32]), ipaddress.IPv4Address(data[38:42])
        mine = own.get(ifname)
        if not mine or sha == mine[0]:
            return
        my_ips = {a.ip for a in mine[1]}
        rnd = self.rounds.get(ifname)
        if op == 2 and tpa in my_ips and rnd and str(spa) in rnd["asked"]:
            rnd["answered"].add(str(spa))  # it answered this device: traffic goes both ways
        if spa in my_ips:
            if self.once_per(("conflict", str(spa), sha), 60):
                self.say("%s: ADDRESS CONFLICT: %s, this device's address, is also used by %s (ARP %s). Devices may "
                         "reach that one instead of this one: give one of them another address." %
                         (ifname, spa, mac_text(sha), "reply" if op == 2 else "request"))
            return
        if int(spa) == 0:
            if tpa in my_ips and self.once_per(("probe", str(tpa), sha), 300):
                self.say("%s: %s is checking whether %s (this device's address) is free: another device may be "
                         "about to use it" % (ifname, mac_text(sha), tpa))
            return
        key = (ifname, str(spa))
        old = self.hosts.get(key)
        if old is None and len(self.hosts) < NETLOG_HOSTS_MAX:
            self.hosts[key] = sha
            self.new_hosts.append((ifname, spa, sha))
        elif old is not None and old != sha:
            self.hosts[key] = sha
            if self.once_per(("moved", str(spa)), 300):
                self.say("%s: %s is now at %s (was %s): a replaced device, or two devices with the same address" %
                         (ifname, spa, mac_text(sha), mac_text(old)))

    def flush_hosts(self):
        if not self.new_hosts:
            return
        by_if = {}
        for ifname, ip, mac in self.new_hosts:
            by_if.setdefault(ifname, []).append("%s (%s)" % (ip, mac_text(mac)))
        for ifname, items in by_if.items():
            for i in range(0, len(items), 16):
                self.say("%s: devices heard on the network: %s" % (ifname, ", ".join(items[i:i + 16])))
        self.new_hosts = []

    def subnets(self, own):
        """Which subnets the other devices use (as /24, their masks aren't known), against this device's own."""
        for ifname, (_mac, mine) in own.items():
            ips = [ipaddress.IPv4Address(ip) for (i, ip) in self.hosts if i == ifname]
            if not ips:
                continue
            groups = {}
            for ip in ips:
                net = ipaddress.IPv4Network("%s/24" % ip, strict=False)
                groups[net] = groups.get(net, 0) + 1
            text = ", ".join("%d on %s" % (n, net) for net, n in sorted(groups.items(), key=lambda g: -g[1]))
            same = sum(1 for ip in ips if any(ip in a.network for a in mine))
            line = "%s: devices heard: %s; this device: %s, %d device%s heard in its subnet" % (
                ifname, text, ", ".join(str(a) for a in mine) or "no address", same, "" if same == 1 else "s")
            if self.summary.get(ifname) != line:
                self.summary[ifname] = line
                self.say(line)
                if mine and not same:
                    self.say("%s: WARNING: no other device heard in this device's subnet (%s), they use %s: check "
                             "this device's IP address and subnet mask" % (
                                 ifname, ", ".join(str(a.network) for a in mine),
                                 ", ".join(str(n) for n in sorted(groups, key=lambda g: -groups[g])[:3])))

    def probe(self, sock, own):
        """ARP probes for this device's addresses (sender 0.0.0.0, RFC 5227): another device using one answers.
        And a two-way check: up to 4 devices heard in this device's subnet are asked for their address (ARP, from
        this device's): if this device hears the network but none of them answers, it isn't heard - the switch may
        be blocking it (port security, MAC filtering, a VLAN), or the link works one way only."""
        for ifname, (mac, mine) in own.items():
            if not mine or not link_text(ifname).startswith("link up"):
                continue
            for a in mine:
                frame = (b"\xff" * 6 + mac + b"\x08\x06" + b"\x00\x01\x08\x00\x06\x04\x00\x01" + mac + b"\x00" * 4 +
                         b"\x00" * 6 + a.ip.packed)
                try:
                    sock.sendto(frame, (ifname, 0))
                except OSError:
                    pass
            peers = [(ip, a) for (i, ip) in self.hosts if i == ifname for a in mine
                     if ipaddress.IPv4Address(ip) in a.network and ipaddress.IPv4Address(ip) != a.ip]
            peers = peers[-4:]  # the last ones first heard
            self.rounds[ifname] = {"asked": {ip for ip, _a in peers}, "answered": set(), "t": time.monotonic()}
            for ip, a in peers:
                frame = (b"\xff" * 6 + mac + b"\x08\x06" + b"\x00\x01\x08\x00\x06\x04\x00\x01" + mac + a.ip.packed +
                         b"\x00" * 6 + ipaddress.IPv4Address(ip).packed)
                try:
                    sock.sendto(frame, (ifname, 0))
                except OSError:
                    pass

    def check_reach(self):
        """The two-way check's result, 5 s after asking; logged when it changes."""
        for ifname, rnd in self.rounds.items():
            if not rnd["asked"] or time.monotonic() - rnd["t"] < 5 or rnd.get("done"):
                continue
            rnd["done"] = True
            ok = bool(rnd["answered"])
            if ok:
                line = "%s: two-way traffic works: %d of %d devices asked answered (%s)" % (
                    ifname, len(rnd["answered"]), len(rnd["asked"]), ", ".join(sorted(rnd["answered"])))
            else:
                line = ("%s: WARNING: none of the %d devices asked in this subnet answered (%s): this device hears the "
                        "network but isn't heard. The switch may be blocking it (port security, MAC filtering, a "
                        "VLAN), another device may have its address, or the link works one way only" %
                        (ifname, len(rnd["asked"]), ", ".join(sorted(rnd["asked"]))))
            if self.reach.get(ifname) != ok:  # changes only: not a line a minute
                self.say(line)
                self.reach[ifname] = ok

    def alive(self):
        m = metrics()
        t = m["throttled"]
        now = [name for bit, name in _THROTTLE if t & (1 << bit)]
        past = [name for bit, name in _THROTTLE if t & (1 << (bit + 16)) and not t & (1 << bit)]
        rec = read_kv(RUN_DIR + "/rec.status").get("state", "")
        self.say("alive: up %s, CPU %s °C, load %.1f, %s, %s, network %s, NDI sources %d%s" % (
            duration(m["uptime"]), m["cpu_temp"], m["load"],
            "power/cooling now: %s" % ", ".join(now) if now else "power/cooling OK" + (
                " (since boot: %s)" % ", ".join(past) if past else ""),
            "; ".join("%s %s" % (n, s) for n, s in sorted(self.links.items())) or "no wired interface",
            TRAFFIC.text(), len(self.sources or {}), ", recording: %s" % rec if rec else ""))

    def check_throttle(self):
        t = throttled() & 0xF
        if self.throttle is not None and t != self.throttle:
            names = [name for bit, name in _THROTTLE if t & (1 << bit)]
            self.say("power/cooling: %s" % (", ".join(names) if names else "OK again"))
        self.throttle = t


def netlog_main():
    nl = NetLog()
    TRAFFIC.start()
    own = nl.own()
    nl.say("network log: %s" % "; ".join("%s (%s, %s)" % (n, iface_driver(n), mac_text(v[0]))
                                          for n, v in sorted(own.items())))
    try:
        sock = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(ETH_P_ARP))
    except OSError as e:
        sock = None
        nl.say("network log: cannot listen to ARP (%s): no address conflicts or other devices in this log" % e)
    last = {"poll": 0, "hosts": 0, "summary": 0, "probe": 0, "alive": time.monotonic()}
    while True:
        now = time.monotonic()
        if now - last["poll"] >= NETLOG_POLL:
            before = nl.addrs
            own = nl.own()
            nl.check_links(own)
            nl.check_addresses(own)
            nl.check_sources()
            nl.check_throttle()
            if nl.addrs != before:
                last["probe"] = 0  # a new address: probed now
            last["poll"] = now
        if sock and now - last["probe"] >= NETLOG_PROBE:
            nl.probe(sock, own)
            last["probe"] = now
        if now - last["hosts"] >= 10:
            nl.flush_hosts()
            last["hosts"] = now
        nl.check_reach()
        if now - last["summary"] >= 30:
            nl.subnets(own)
            last["summary"] = now
        if now - last["alive"] >= NETLOG_ALIVE:
            nl.alive()
            last["alive"] = now
        if not sock:
            time.sleep(1)
            continue
        r, _w, _x = select.select([sock], [], [], 1)
        if r:
            try:
                data, addr = sock.recvfrom(2048)
            except OSError:
                continue
            if addr[2] != socket.PACKET_OUTGOING:
                nl.arp(data, addr[0], own)


# ---------------------------------------------------------------- broker (root): the only part that changes things

BROKER_MAX = UPDATE_MAX * 4 // 3 + 4 * BODY_MAX  # an update package is the largest request
API_TOKEN_NOTE = "/etc/pindi/api-token.note"
_api_fail_logged = {}


def _send_msg(sock, obj):
    data = json.dumps(obj).encode()
    sock.sendall(struct.pack("!I", len(data)) + data)


def _recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(min(n - len(buf), 1 << 20))
        if not chunk:
            raise ConnectionError("closed")
        buf += chunk
    return bytes(buf)


def _recv_msg(sock, limit):
    (n,) = struct.unpack("!I", _recv_exact(sock, 4))
    if n > limit:
        raise ValueError("message too large")
    return json.loads(_recv_exact(sock, n))


def broker(op, **args):
    """Front end: ask the broker. None if it can't be reached."""
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(300)
            s.connect(BROKER_SOCK)
            _send_msg(s, dict(args, op=op))
            return _recv_msg(s, 16 << 20)
    except (OSError, ValueError, ConnectionError) as e:
        log("broker %s: %s" % (op, e))
        return None


def token_ok(given):
    return isinstance(given, str) and bool(given) and secrets.compare_digest(given.encode(), api_token().encode())


def api_failure(ip):
    """Wrong API token: slowed down (and logged at most once a minute per address), never locked out."""
    now = time.time()
    if now - _api_fail_logged.get(ip, 0) > 60:
        _api_fail_logged[ip] = now
        log("api: wrong or missing token from %s" % ip)
    time.sleep(1)


def check_login(user, password, ip):
    """None for an administrator's right user and password, else {"code", "error"} (lockouts counted)."""
    key = (str(ip), user.lower())
    wait = max(LOGIN_LOCK.blocked(key), ADDRESS_LOCK.blocked(key[0]))
    if wait:
        log("login refused: %s from %s is locked out for %d s" % (user, ip, wait))
        return {"code": 429, "error": "Too many failed sign-ins. Try again in %d minute%s." %
                ((wait + 59) // 60, "" if wait <= 60 else "s")}
    if user and len(user) <= 64 and is_admin(user) and check_password(user, password):
        LOGIN_LOCK.success(key)
        return None
    LOGIN_LOCK.failure(key)
    ADDRESS_LOCK.failure(key[0])
    log("login failed: %r from %s" % (user[:64], ip))
    time.sleep(2)
    return {"code": 401, "error": "Wrong user or password, or the user is not an administrator."}


def op_login(user="", password="", ip=""):
    user, password = str(user).strip(), str(password)
    err = check_login(user, password, ip)
    if err:
        return err
    token = SESSIONS.create(user)
    notes = []
    if password in WELL_KNOWN_PASSWORDS:
        notes.append("You signed in with a well-known default password. Please change it under Settings, Password.")
    if os_update_overdue():
        notes.append("No operating-system updates have been installed for over %d days: install them "
                     "(System) or set a daily time (Device settings)." % OS_UPDATE_OVERDUE_DAYS)
    if notes:
        SESSIONS.get(token)["flash"] = ("warn", " ".join(notes))
    log("login: %s from %s" % (user, ip))
    return {"token": token}


def op_api_login(user="", password="", ip=""):
    """POST /api/v1/token: an administrator's user and password give the API token (the endpoint manager adds
    devices this way, so nobody copies tokens by hand). Same lockouts as signing in."""
    user, password = str(user).strip(), str(password)
    err = check_login(user, password, ip)
    if err:
        return [err["code"], {"error": err["error"]}]
    log("api: token given to %s from %s" % (user, ip))
    return [200, {"token": api_token()}]


def op_session(token="", pop_flash=False, with_secrets=False):
    s = SESSIONS.get(token)
    if not s:
        return None
    out = {"user": s["user"], "csrf": s["csrf"], "net": NET.seconds_left() if NET.pending() else None}
    if pop_flash:
        out["flash"], s["flash"] = s["flash"], None
    if with_secrets:
        wifi = read_wifi_config()
        out["secrets"] = {"api_token": api_token(), "token_note": read_text(API_TOKEN_NOTE).strip(),
                          "wifi": {"ssid": wifi["ssid"], "psk": bool(wifi["psk"]), "country": wifi["country"]},
                          "ssids": wifi_scan() if wifi_enabled() else []}
    return out


def op_logout(token=""):
    SESSIONS.drop(token)
    return {}


def _restart(s):
    log("video restart requested by %s" % s["user"])
    later(0.5, restart_media)
    return ("ok", "Video and outgoing streams are restarting.")


def _reboot(s):
    log("reboot requested by %s" % s["user"])
    later(1, run, "systemctl", "reboot")
    return {"page": "reboot"}


def _network_confirm(s):
    NET.confirm()
    return ("ok", "Network settings kept.")


def _network_revert(s):
    NET.revert()
    return ("ok", "Previous network settings restored.")


ACTIONS = {
    "/output": lambda s, f: act_output(f), "/outgoing": lambda s, f: act_outgoing(f),
    "/csi": lambda s, f: act_csi(f), "/network": lambda s, f: act_network(f), "/wifi": lambda s, f: act_wifi(f),
    "/network/confirm": lambda s, f: _network_confirm(s), "/network/revert": lambda s, f: _network_revert(s),
    "/password": act_password, "/device": lambda s, f: act_device(f), "/restore": lambda s, f: act_restore(f),
    "/reset": lambda s, f: act_reset(), "/identify": lambda s, f: act_identify(f),
    "/update": lambda s, f: act_update(f), "/os-update": lambda s, f: act_os_update_now(),
    "/api-token": lambda s, f: act_api_token(), "/restart": lambda s, f: _restart(s),
    "/reboot": lambda s, f: _reboot(s), "/tls": lambda s, f: act_tls(f), "/tls/self": lambda s, f: act_tls_self(),
    "/recording": lambda s, f: act_recording(f), "/recording/eject": lambda s, f: act_eject(),
    "/cec-remote": lambda s, f: act_cec_remote(f), "/mixer": lambda s, f: act_mixer(f),
    "/mixer/set": lambda s, f: act_mixer_set(f),
}


def op_action(token="", csrf="", path="", form=None):
    """A change from the web interface: only for a valid session with its CSRF token (checked here, not by
    the front end)."""
    s = SESSIONS.get(token)
    if not s or not isinstance(csrf, str) or not secrets.compare_digest(csrf.encode(), s["csrf"].encode()):
        return {"login": True}
    if path == "/logout":
        SESSIONS.drop(token)
        return {"logout": True}
    fn = ACTIONS.get(path)
    if not fn:
        return {"code": 404}
    form = {str(k): str(v) for k, v in (form or {}).items()} if isinstance(form, dict) else {}
    try:
        r = fn(s, form)
    except GuardError as e:  # a change that did not read back from the card as written
        r = ("err", str(e))
    if isinstance(r, dict):
        return r
    s["flash"] = r
    return {"redirect": "/update" if path == "/update" and r[0] == "ok" else "/"}


def op_api_auth(token="", ip=""):
    if token_ok(token):
        return True
    api_failure(ip)
    return False


def op_api_post(token="", ip="", path="", data=None):
    if not token_ok(token):
        api_failure(ip)
        return [401, {"error": "missing or wrong API token"}]
    try:
        return list(api_post(str(path), data if isinstance(data, dict) else {}))
    except GuardError as e:  # a change that did not read back from the card as written
        return [500, {"ok": False, "error": str(e)}]


def op_http_token(token="", ip=""):
    """A token sent over plain HTTP went over the network unencrypted: if it is the valid one, it is replaced."""
    if not token_ok(token):
        return False
    try:
        os.remove(API_TOKEN_FILE)
    except OSError:
        pass
    api_token()
    write_atomic(API_TOKEN_NOTE, "Replaced on %s: the previous token was sent over plain HTTP (not HTTPS) "
                                 "from %s.\n" % (time.strftime("%Y-%m-%d %H:%M"), ip), 0o600)
    log("api: the token was sent over plain HTTP from %s: replaced with a new one" % ip)
    return True


BROKER_OPS = {"login": op_login, "session": op_session, "logout": op_logout, "action": op_action,
              "api_auth": op_api_auth, "api_post": op_api_post, "api_login": op_api_login,
              "http_token": op_http_token}


class BrokerHandler(socketserver.BaseRequestHandler):
    def handle(self):
        cred = self.request.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
        _pid, uid, _gid = struct.unpack("3i", cred)
        if uid not in self.server.allowed:
            return
        self.request.settimeout(120)
        try:
            msg = _recv_msg(self.request, BROKER_MAX)
            fn = BROKER_OPS[msg.pop("op")]
        except (OSError, ValueError, KeyError, TypeError, ConnectionError):
            return
        try:
            result = fn(**msg)
        except TypeError:
            result = {"code": 400}
        except Exception:
            log("broker: %s" % traceback.format_exc())
            result = {"code": 500}
        try:
            _send_msg(self.request, result)
        except OSError:
            pass


class BrokerServer(socketserver.ThreadingUnixStreamServer):
    daemon_threads = True


def broker_main():
    """Root, no network access (pindi-webd.service): serves the front end on BROKER_SOCK."""
    try:
        web = pwd.getpwnam(WEB_USER)
        allowed, gid = {0, web.pw_uid}, web.pw_gid
    except KeyError:
        allowed, gid = {0}, 0
    os.makedirs(BROKER_DIR, exist_ok=True)
    os.chown(BROKER_DIR, 0, gid)
    os.chmod(BROKER_DIR, 0o750)
    os.makedirs(CTL_DIR, exist_ok=True)
    os.chmod(CTL_DIR, 0o755)
    if update_state() != "running":
        shutil.rmtree(UPDATE_DIR, ignore_errors=True)  # an earlier update's unpacked files
    ensure_cert()

    def watch():  # a new address or host name: a certificate that matches it; damaged or foreign configuration
        while True:
            time.sleep(60)
            try:
                ensure_cert()
            except Exception as e:
                log("tls: %s" % e)
            try:
                # Not while an update installs (until its reboot): an older version's installer writes the boot
                # files without the guard's lock and copies, and they must not be put back underneath it.
                if update_state() not in ("running", "done"):
                    guard_check()
            except Exception as e:
                log("guard: %s" % e)
    threading.Thread(target=watch, daemon=True).start()
    try:
        os.remove(BROKER_SOCK)
    except FileNotFoundError:
        pass
    old = os.umask(0o117)
    srv = BrokerServer(BROKER_SOCK, BrokerHandler)
    os.umask(old)
    os.chown(BROKER_SOCK, 0, gid)
    srv.allowed = allowed
    log("PiNDI web broker on %s" % BROKER_SOCK)
    srv.serve_forever()


# ---------------------------------------------------------------- front end (pindi-web): HTTP

class Handler(http.server.BaseHTTPRequestHandler):
    server_version = "PiNDI"
    sys_version = ""
    timeout = REQUEST_TIMEOUT

    def log_message(self, fmt, *args):
        pass

    # --- plumbing
    def cookie_token(self):
        try:
            c = http.cookies.SimpleCookie(self.headers.get("Cookie", ""))
        except http.cookies.CookieError:
            return None
        return c["pindi_session"].value if "pindi_session" in c else None

    def session(self, **opts):
        token = self.cookie_token()
        return broker("session", token=token, **opts) if token else None

    def given_token(self):
        given = self.headers.get("X-API-Key", "")
        auth = self.headers.get("Authorization", "")
        if auth.lower().startswith("bearer "):
            given = auth[7:].strip()
        return given

    def send(self, code, body, ctype="text/html; charset=utf-8", headers=()):
        data = body.encode() if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy", "default-src 'self'")
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def redirect(self, where, headers=()):
        self.send_response(303)
        self.send_header("Location", where)
        self.send_header("Content-Length", "0")
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers()

    def unavailable(self):
        return self.send(503, "The web interface's broker (pindi-webd) is not running.", "text/plain")

    def body(self, limit=BODY_MAX):
        """The request body, or None (and an error sent) when its length is missing, invalid or over limit.
        The connection's timeout bounds how long a slow sender can take."""
        length = self.headers.get("Content-Length", "0").strip()
        if not length.isdigit():  # also refuses negative lengths, which would read until the client closes
            self.send(400, "Bad Content-Length", "text/plain")
            return None
        if int(length) > limit:
            self.send(413, "Request too large", "text/plain")
            return None
        try:
            return self.rfile.read(int(length))
        except OSError:  # timed out or dropped
            self.close_connection = True
            return None

    def thumb(self, name):
        """An output's picture (name out<n>, from the player) or an input's (in<n>, from the sender). Asking for it
        keeps it being made (for 15 s); the first request may find none yet."""
        req = "%s/%s.thumbreq" % (WEB_RUN, name)
        try:
            with open(req, "a"):
                os.utime(req)
            with open("%s/%s.jpg" % (RUN_DIR, name), "rb") as f:
                return self.send(200, f.read(), "image/jpeg")
        except OSError:
            return self.send(404, "", "text/plain")

    def sdp(self, n):
        """Input n's session description (H.264 RTP), written by the sender with the first keyframe."""
        try:
            with open("%s/in%d.sdp" % (RUN_DIR, n), "rb") as f:
                return self.send(200, f.read(), "application/sdp", [
                    ("Content-Disposition", 'attachment; filename="pindi-%s-in%d.sdp"' % (SERIAL, n))])
        except OSError:
            return self.send(404, "No SDP file: input %d isn't sending H.264 RTP (yet)." % n, "text/plain")

    def api_data(self, raw):
        """An API request body (JSON or form data) as a dict, or None (and a 400 sent)."""
        raw = raw.decode("utf-8", "replace")
        try:
            data = json.loads(raw) if raw.strip().startswith("{") else {
                k: v[0] for k, v in urllib.parse.parse_qs(raw, keep_blank_values=True).items()}
        except ValueError:
            self.send(400, json.dumps({"error": "body must be JSON or form data"}), "application/json")
            return None
        return data if isinstance(data, dict) else {}

    def form(self, limit=BODY_MAX):
        raw = self.body(limit)
        if raw is None:
            return None
        return {k: v[0] for k, v in urllib.parse.parse_qs(raw.decode("utf-8", "replace"),
                                                           keep_blank_values=True).items()}

    # --- routes
    def do_GET(self):
        path = urllib.parse.urlparse(self.path).path
        if path == "/style.css":
            return self.send(200, CSS, "text/css")
        if path == "/app.js":
            return self.send(200, JS, "application/javascript")
        if path == "/mixer.js":
            return self.send(200, MIXER_JS, "application/javascript")
        if path in ("/favicon.svg", "/favicon.ico"):
            return self.send(200, FAVICON, "image/svg+xml")
        if path.startswith("/api/v1/"):
            if not broker("api_auth", token=self.given_token(), ip=self.client_address[0]):
                return self.send(401, json.dumps({"error": "missing or wrong API token"}), "application/json")
            if path == "/api/v1/status":
                return self.send(200, json.dumps(api_status(), indent=1), "application/json")
            if path == "/api/v1/update":
                return self.send(200, json.dumps({"state": update_state(), "log": read_text(UPDATE_LOG)[-20000:]}),
                                 "application/json")
            m = re.match(r"^/api/v1/outputs/(\d)/thumb\.jpg$", path)
            if m:
                return self.thumb("out" + m.group(1))
            m = re.match(r"^/api/v1/inputs/(\d)/stream\.sdp$", path)
            if m:
                return self.sdp(int(m.group(1)))
            return self.send(404, json.dumps({"error": "unknown endpoint"}), "application/json")
        s = self.session(pop_flash=path == "/", with_secrets=path in ("/", "/diagnostics"))
        if path == "/login":
            nxt = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query).get("next", [""])[0]
            return self.redirect(nxt if s and nxt in LOGIN_NEXT else "/") if s else self.send(200, login_page("", nxt))
        if not s:
            if path in LOGIN_NEXT:
                return self.redirect("/login?next=" + urllib.parse.quote(path))
            return self.redirect("/login") if path == "/" else self.send(401, "Unauthorized", "text/plain")
        if path == "/":
            return self.send(200, dashboard(s))
        if path == "/mixer":
            return self.send(200, mixer_page(s))
        if path == "/mixer/state":
            return self.send(200, json.dumps(mixer_state()), "application/json")
        if path == "/logs":
            return self.send(200, logs_page(s, urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)))
        if path == "/os-update":
            return self.send(200, os_update_page(s))
        if path == "/update":
            return self.send(200, update_page(s))
        if path == "/update/log":
            return self.send(200, json.dumps({"state": update_state(), "log": read_text(UPDATE_LOG)[-20000:]}),
                             "application/json")
        m = re.match(r"^/thumb/(\d|in\d)\.jpg$", path)
        if m:
            return self.thumb(m.group(1) if m.group(1).startswith("in") else "out" + m.group(1))
        m = re.match(r"^/in(\d)\.sdp$", path)
        if m:
            return self.sdp(int(m.group(1)))
        stamp = time.strftime("%Y%m%d-%H%M")
        if path == "/diagnostics":
            return self.send(200, diagnostics_text(s["secrets"]["wifi"]), "text/plain; charset=utf-8", [
                ("Content-Disposition", 'attachment; filename="pindi-%s-diagnostics-%s.txt"' % (SERIAL, stamp))])
        if path == "/backup":
            return self.send(200, backup_json(), "application/json", [
                ("Content-Disposition", 'attachment; filename="pindi-%s-settings-%s.json"' % (SERIAL, stamp))])
        if path == "/api/status":
            st = {"ip": live_network()["address"], "rollback": s["net"], "net": TRAFFIC.text()}
            st["health"], st["power"] = health()
            for o in outputs():
                for k in ("state", "target", "source", "video", "shown", "format", "audio", "latency"):
                    st["out%d.%s" % (o["n"], k)] = o[k]
                if o["cec_remote"] and o["enabled"]:  # the remote's state; seq, key and name for Learn
                    c = cec_status(o["n"])
                    st["out%d.cec" % o["n"]] = c["text"]
                    for f in ("seq", "key", "name"):
                        st["out%d.cec_%s" % (o["n"], f)] = c[f]
                if o["overlay"]:
                    st["out%d.overlay" % o["n"]] = o["overlay_state"]
            # Status files only: cheap enough to poll (no device enumeration).
            for n, conf in configured_inputs(read_env()).items():
                if conf.get("ENABLED") == "1":
                    st["in%d.state" % n] = read_kv("%s/in%d.status" % (RUN_DIR, n)).get("state", "starting")
            rec = recording()
            st["rec.state"], st["rec.drive"] = rec["state"], rec["drive_text"]
            for i in rec["inputs"]:
                st["in%d.rec" % i["slot"]] = i["state"]
            return self.send(200, json.dumps(st), "application/json")
        self.send(404, "Not found", "text/plain")

    def do_POST(self):
        path = urllib.parse.urlparse(self.path).path
        if path == "/api/v1/token":  # the one API request without a token: a sign-in instead
            raw = self.body()
            data = None if raw is None else self.api_data(raw)
            if data is None:
                return
            r = broker("api_login", user=str(data.get("user", "")), password=str(data.get("password", "")),
                       ip=self.client_address[0])
            if not r:
                return self.send(503, json.dumps({"error": "broker not running"}), "application/json")
            return self.send(r[0], json.dumps(r[1]), "application/json")
        if path.startswith("/api/v1/"):
            token, ip = self.given_token(), self.client_address[0]
            if not broker("api_auth", token=token, ip=ip):  # before reading the body
                return self.send(401, json.dumps({"error": "missing or wrong API token"}), "application/json")
            if path == "/api/v1/update":
                # The package itself is the body (application/octet-stream); ?downgrade=1 allows older versions.
                raw = self.body(UPDATE_MAX)
                if raw is None:
                    return
                query = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
                data = {"package": base64.b64encode(raw).decode(), "downgrade": query.get("downgrade", [""])[0]}
            else:
                raw = self.body()
                data = None if raw is None else self.api_data(raw)
                if data is None:
                    return
            r = broker("api_post", token=token, ip=ip, path=path, data=data)
            if not r:
                return self.send(503, json.dumps({"error": "broker not running"}), "application/json")
            return self.send(r[0], json.dumps(r[1]), "application/json")
        if path == "/update" and not self.session():
            return self.redirect("/login")  # the one large body: only read for a signed-in user
        form = self.form(UPDATE_MAX * 4 // 3 + BODY_MAX if path == "/update" else BODY_MAX)
        if form is None:
            return
        if path == "/login":
            r = broker("login", user=form.get("user", ""), password=form.get("password", ""),
                       ip=self.client_address[0])
            if r is None:
                return self.unavailable()
            nxt = form.get("next", "")
            if "token" in r:
                return self.redirect(nxt if nxt in LOGIN_NEXT else "/", [(
                    "Set-Cookie", "pindi_session=%s; Path=/; Secure; HttpOnly; SameSite=Strict" % r["token"])])
            return self.send(r.get("code", 401), login_page(r.get("error", ""), nxt))
        r = broker("action", token=self.cookie_token() or "", csrf=form.pop("csrf", ""), path=path, form=form)
        if r is None:
            return self.unavailable()
        if r.get("login"):
            return self.redirect("/login")
        if r.get("logout"):
            return self.redirect("/login", [("Set-Cookie", "pindi_session=; Path=/; Secure; Max-Age=0")])
        if "json" in r:  # the mixer's control page: an answer for its script, not a page
            return self.send(r.get("code", 200), json.dumps(r["json"]), "application/json")
        if r.get("page") == "reboot":
            return self.send(200, page("PiNDI", '<div class="card"><h2>Rebooting&hellip;</h2>'
                                                 '<p>The device will be back in about 20 seconds.</p></div>'))
        if "redirect" in r:
            return self.redirect(r["redirect"])
        self.send(r.get("code", 404), "Not found", "text/plain")


class RedirectHandler(Handler):
    """Plain HTTP (port 80). Browsers asking for a page are sent to HTTPS. Nothing else is accepted: no
    sign-in, no form, no API call, so nothing is redirected with its body. A request carrying the valid API
    token has already sent it unencrypted, so that token is replaced (the client must then be fixed)."""

    def refuse(self):
        token = self.given_token()
        leaked = bool(token) and broker("http_token", token=token, ip=self.client_address[0])
        msg = "Use https:// - plain HTTP is not accepted for sign-in, forms or the API."
        if leaked:
            msg += (" The API token sent here travelled unencrypted and has been replaced: get the new one from "
                    "Device settings and use https:// in the client.")
        self.close_connection = True
        self.send(403, json.dumps({"error": msg}) + "\n", "application/json", [("Connection", "close")])

    def do_GET(self):
        if self.given_token() or self.path.startswith("/api/"):
            return self.refuse()
        host = self.headers.get("Host", "")
        if not re.match(r"^[A-Za-z0-9.-]{1,253}(:\d{1,5})?$", host):
            host = self.connection.getsockname()[0]  # no usable Host header: the address it came in on
        host = host.rsplit(":", 1)[0] if host.count(":") == 1 else host
        if PORT != 443:
            host += ":%d" % PORT
        self.send_response(301)
        self.send_header("Location", "https://%s%s" % (host, self.path if self.path.startswith("/") else "/"))
        self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()

    do_HEAD = do_GET
    do_POST = do_PUT = do_DELETE = do_PATCH = refuse


class Server(http.server.ThreadingHTTPServer):
    """At most MAX_CONNECTIONS handled at once (shared by both ports), MAX_PER_ADDRESS from one address. With
    tls, the handshake runs in the connection's own thread under REQUEST_TIMEOUT, so a slow client can't
    hold up the others."""
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 64
    conn_lock = threading.Lock()
    conns = {}  # address -> connections being handled

    def __init__(self, addr, handler, tls=None):
        self.tls = tls
        super().__init__(addr, handler)

    def _release(self, ip):
        with self.conn_lock:
            self.conns[ip] -= 1
            if not self.conns[ip]:
                del self.conns[ip]

    def process_request(self, request, client_address):
        ip = client_address[0]
        with self.conn_lock:
            busy = sum(self.conns.values()) >= MAX_CONNECTIONS or self.conns.get(ip, 0) >= MAX_PER_ADDRESS
            if not busy:
                self.conns[ip] = self.conns.get(ip, 0) + 1
        if busy:
            self.shutdown_request(request)  # too many at once: drop this one
            return
        try:
            super().process_request(request, client_address)
        except Exception:
            self._release(ip)
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self._release(client_address[0])

    def finish_request(self, request, client_address):
        request.settimeout(REQUEST_TIMEOUT)
        if not self.tls:
            return super().finish_request(request, client_address)
        try:
            conn = self.tls.wrap_socket(request, server_side=True)
        except (ssl.SSLError, OSError):
            return  # not TLS, a refused certificate, or too slow
        try:
            self.RequestHandlerClass(conn, client_address, self)
        finally:
            conn.close()

    def handle_error(self, request, client_address):
        pass  # broken connections are normal (browsers, port scans)


def main():
    if "--broker" in sys.argv:
        return broker_main()
    if "--guard" in sys.argv:
        return guard_main(sys.argv[sys.argv.index("--guard") + 1:])
    if "--netlog" in sys.argv:
        return netlog_main()
    if os.geteuid() == 0:
        log("warning: the front end is running as root; it is meant to run as %s (pindi-web.service)" % WEB_USER)
    TRAFFIC.start()
    srv = Server(("", PORT), Handler, tls_context())
    if HTTP_PORT:
        threading.Thread(target=Server(("", HTTP_PORT), RedirectHandler).serve_forever, daemon=True).start()
    log("PiNDI web interface on https port %d%s" % (PORT, " (http %d redirects)" % HTTP_PORT if HTTP_PORT else ""))
    srv.serve_forever()


if __name__ == "__main__":
    sys.exit(main())
