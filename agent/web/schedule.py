"""Scheduled reboots and operating-system updates (systemd timers)."""
import os
import re
import time

from .util import log, read_text, run, write_atomic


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


OS_UPDATE_OVERDUE_DAYS = 30


def last_package_update():
    """When packages last changed (OS update, install.sh's upgrade, apt by hand)."""
    try:
        return os.path.getmtime("/var/lib/dpkg/status")
    except OSError:
        return 0


def os_update_overdue():
    return time.time() - last_package_update() > OS_UPDATE_OVERDUE_DAYS * 86400
