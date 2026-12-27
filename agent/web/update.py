"""Software updates: signed update packages and the operating system's updates."""
import base64
import hashlib
import os
import re
import shutil
import tarfile
import time

from .health import version
from .pages import page
from .schedule import OS_UPDATE_LOG, os_update_text
from .util import esc, log, read_text, run


UPDATE_DIR = "/var/lib/pindi/update"


UPDATE_LOG = "/var/log/pindi-update.log"


UPDATE_UNIT = "pindi-update"


UPDATE_MAX = 32 * 1024 * 1024


UPDATE_NEEDS = ("install.sh", "sources.tar", "pindi-web.py", "VERSION")


UPDATE_KEY = "/usr/share/pindi/update-key.pub"  # installed from update-key.pub; make-update.sh signs with its pair


UPDATE_MEMBERS = 200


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
    """"1.10.2" > "1.9" (numbers compared as numbers); "2.0.0-rc1" < "2.0.0-rc2" < "2.0.0"."""
    release, sep, pre = v.partition("-")
    parts = [(0, int(p), "") if p.isdigit() else (1, 0, p) for p in re.findall(r"\d+|[^\d.+~-]+", pre)]
    return [int(n) for n in re.findall(r"\d+", release)], not sep, parts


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
    body = ('<section class="card"><nav class="top"><a href="./">&larr; Back</a></nav><h2>Software update</h2>'
            '<p><span data-k="update_state" class="state">%s</span></p><pre class="log" id="update-log">%s</pre>'
            '</section>' % (text[state], esc(read_text(UPDATE_LOG)[-20000:])))
    return page("Update", body, session["user"], session["csrf"])


def os_update_page(session):
    body = ('<section class="card"><nav class="top"><a href="./">&larr; Back</a></nav><h2>OS update log</h2>'
            '<p>%s</p><pre class="log">%s</pre></section>' %
            (os_update_text(), esc(read_text(OS_UPDATE_LOG)[-20000:] or "No OS update has run from this device.")))
    return page("OS updates", body, session["user"], session["csrf"])
