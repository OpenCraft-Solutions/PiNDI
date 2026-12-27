"""Small helpers: logging, running commands, reading and atomically writing files, HTML escaping."""
import grp
import html
import os
import subprocess
import tempfile
import threading


def log(msg):
    print(msg, flush=True)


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


PC_SERIAL_FILE = "/etc/pindi/serial"
# The Pi's model (a PC has none). tests/web names a file of its own, to stand in for a Pi or a PC.
MODEL_FILE = os.environ.get("PINDI_MODEL_FILE", "/proc/device-tree/model")


def serial_number():
    """The Pi's serial number; on a PC the one install.sh made (PC_SERIAL_FILE)."""
    s = read_text("/sys/firmware/devicetree/base/serial-number").strip("\x00\r\n ")
    return s or read_text(PC_SERIAL_FILE).strip() or "unknown"


def model_name():
    """The Pi's model, or the PC's maker and product name (DMI)."""
    model = read_text(MODEL_FILE).strip("\x00\r\n ")
    if model:
        return model
    dmi = [read_text("/sys/class/dmi/id/%s" % k).strip() for k in ("sys_vendor", "product_name")]
    junk = ("", "To be filled by O.E.M.", "Default string", "System manufacturer", "System Product Name")
    return " ".join(d for d in dmi if d not in junk) or "unknown"


SERIAL = serial_number()
MODEL = model_name()
# A Raspberry Pi, or a PC (x86 Linux): no boot partition with config.txt and cmdline.txt, no camera connectors, no
# Wi-Fi switched in config.txt.
IS_PI = MODEL.startswith("Raspberry Pi") or "Compute Module" in MODEL


def read_kv(path):
    st = {}
    for line in read_text(path).splitlines():
        k, _, v = line.partition("=")
        st[k] = v
    return st


def size_text(b):
    b = float(b or 0)
    for unit in ("bytes", "KB", "MB", "GB"):
        if b < 1000:
            return ("%.0f %s" if unit in ("bytes", "KB") or b >= 100 else "%.1f %s") % (b, unit)
        b /= 1000
    return "%.1f TB" % b


def esc(v):
    return html.escape(str(v or ""), quote=True)


def valid_name(s):
    return len(s) <= 200 and not any(ord(c) < 32 for c in s)


class FormError(Exception):
    """A form value that can't be used: its message is shown to the user."""
