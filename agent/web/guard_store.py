"""The configuration guard's verified copies: the lock, reading back from the card, saving."""
import contextlib
import fcntl
import hashlib
import os
import tempfile
import threading

from .config import CMDLINE_TXT, CONFIG_TXT, ENV_FILE, ENV_LINE
from .util import IS_PI, log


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
    """(path, kind): "boot" files take effect at the next boot, "settings" when the player restarts. A PC has no
    boot files of PiNDI's (its boot loader is its own)."""
    if not IS_PI:
        return [(ENV_FILE, "settings")]
    return [(CONFIG_TXT, "boot"), (CMDLINE_TXT, "boot"), (ENV_FILE, "settings")]


def guard_copy(path):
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
        return all(ENV_LINE.match(l) for l in lines if l and not l.startswith("#"))
    return True


def _guard_unpack(path, blob):
    """The content in a copy's file, if its checksum matches and it checks out; else None."""
    head, nl, data = (blob or b"").partition(b"\n")
    if not nl or head != b"sha256 " + hashlib.sha256(data).hexdigest().encode() or not guard_valid(path, data):
        return None
    return data


def guard_load(path):
    """The verified copy of path, or None."""
    try:
        with open(guard_copy(path), "rb") as f:
            return _guard_unpack(path, f.read())
    except OSError:
        return None


def guard_base(path):
    """The text a PiNDI edit of path starts from: its verified copy if there is one (never a damaged or foreign
    file), else the file (no copy yet). A damaged copy stops the edit: the file may be damaged too, and would
    become the new copy (see guard_check)."""
    copy = guard_load(path)
    if copy is None and os.path.exists(guard_copy(path)):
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
        if guard_load(path) == data:
            return True
        os.makedirs(GUARD_DIR, mode=0o700, exist_ok=True)
        copy = guard_copy(path)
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
        return guard_load(path) == data


def guard_history():
    """The status file's lines (as text even if damaged: it must not stop a recovery or the System card)."""
    try:
        with open(GUARD_STATUS, "rb") as f:
            return f.read().decode("utf-8", "replace").splitlines()
    except OSError:
        return []
