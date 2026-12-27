"""Capture devices: stable device paths and the modes a device offers."""
import os
import re
import subprocess


def stable_path(dev, by_port=False, kind="v4l"):
    """/dev/v4l/by-id (or by-path) link for /dev/videoN, so the setting survives re-plugging
    (kind "serial": /dev/serial's, for a serial port).
    by_port: by-path only. Identical cards without a serial number share one by-id link, which
    then points at either of them; the USB port tells them apart."""
    for d in ("by-path",) if by_port else ("by-id", "by-path"):
        d = "/dev/%s/%s" % (kind, d)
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
