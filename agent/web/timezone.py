"""The time zone: the list of zones and the current one."""
from .util import run


_tz_cache = []


def timezones():
    if not _tz_cache:
        _tz_cache.extend(run("timedatectl", "list-timezones").stdout.split() or ["UTC"])
    return _tz_cache


def current_timezone():
    return run("timedatectl", "show", "-p", "Timezone", "--value").stdout.strip() or "UTC"
