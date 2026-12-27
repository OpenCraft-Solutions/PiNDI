"""The device name: shown in the pages, used as the host name and in NDI names."""
import re
import socket

from .ndi_config import ndi_settings
from .util import read_text, run, write_atomic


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


def hostname_for(name):
    """A valid host name from a free-form device name ("Lobby left" -> "Lobby-left")."""
    h = re.sub(r"[^A-Za-z0-9-]+", "-", name).strip("-")[:63].strip("-")
    return h or "PiNDI"
