"""The configuration guard: checks config.txt, cmdline.txt and the settings against their verified
copies and puts back a damaged or foreign file (pindi-web.py --guard, and every minute in the broker)."""
import os
import sys
import time

from .guard_store import (guard_copy, GUARD_DIR, guard_files, guard_history, guard_load, guard_lock,
                          GUARD_PENDING, GUARD_REBOOTS, guard_save, GUARD_STATUS, guard_valid, read_card,
                          write_bytes)
from .util import log, run, write_atomic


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
                copy = guard_load(path)
                live = read_card(path)
                if copy is None:
                    if os.path.exists(guard_copy(path)):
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
