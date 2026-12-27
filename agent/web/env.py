"""The device settings in /etc/default/pindi (over the defaults in /usr/share/pindi/pindi.conf)."""
import re

from .config import ENV_FILE, ENV_LINE
from .guard_store import guard_base, guard_lock, guard_save, GuardError
from .util import read_text, write_atomic


def read_env(text=None):
    """The settings (from the file, or from text)."""
    values = {}
    for line in (read_text(ENV_FILE) if text is None else text).splitlines():
        m = ENV_LINE.match(line.strip())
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
