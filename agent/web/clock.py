"""Whether the clock is synchronised (NTP), for the status shown."""
import re
import time

from .util import esc, run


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
