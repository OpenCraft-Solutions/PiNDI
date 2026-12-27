"""The HTTPS certificate: the device's own (self-signed, made again when its names change) or an uploaded
one."""
import base64
import grp
import hashlib
import os
import re
import socket
import ssl
import subprocess
import tempfile
import threading
import time

from .config import TLS_DIR, WEB_USER
from .network import ether_interfaces, wifi_interfaces
from .util import log, read_text, run, write_atomic


TLS_CERT, TLS_KEY = TLS_DIR + "/cert.pem", TLS_DIR + "/key.pem"


TLS_SELF = TLS_DIR + "/self-signed"  # while the certificate is the device's own: the names it was made for


TLS_UPLOADED = TLS_DIR + "/uploaded"  # while it is one uploaded in Device settings (install.sh keeps it)


def tls_names():
    """What the device is reached as: host name, <name>.local and every current IPv4 address."""
    host = socket.gethostname()
    ifaces = set(ether_interfaces() + wifi_interfaces())
    ips = set()
    for line in run("ip", "-4", "-o", "addr", "show", "scope", "global").stdout.splitlines():
        parts = line.split()
        if len(parts) >= 4 and parts[1] in ifaces:
            ips.add(parts[3].split("/")[0])
    return ["DNS:%s" % host, "DNS:%s.local" % host] + ["IP:%s" % a for a in sorted(ips)]


def tls_permissions():
    """Key readable by the front end (it serves TLS), nobody else."""
    try:
        gid = grp.getgrnam(WEB_USER).gr_gid
    except KeyError:
        gid = 0
    os.makedirs(TLS_DIR, mode=0o750, exist_ok=True)
    os.chown(TLS_DIR, 0, gid)
    os.chmod(TLS_DIR, 0o750)
    for path, mode in ((TLS_KEY, 0o640), (TLS_CERT, 0o644)):
        if os.path.exists(path):
            os.chown(path, 0, gid)
            os.chmod(path, mode)


def ensure_cert():
    """Broker: the device's own certificate, made again when the device gets a host name or address it doesn't
    cover (so it keeps matching the address in the browser), with the same key. An address that is only missing
    is no reason: at boot the broker starts before the network has one, and Wi-Fi can be out of range. An
    uploaded certificate is left alone."""
    have = os.path.exists(TLS_CERT) and os.path.exists(TLS_KEY)
    if have and not os.path.exists(TLS_SELF):
        tls_permissions()
        return
    names = tls_names()
    if have and set(names) <= set(read_text(TLS_SELF).split()):
        tls_permissions()
        return
    os.makedirs(TLS_DIR, mode=0o750, exist_ok=True)
    fd, key = tempfile.mkstemp(prefix=".key.", dir=TLS_DIR)
    os.close(fd)
    cert = key + ".crt"
    # The key stays: clients that pin it (rather than the whole certificate) keep trusting the device.
    keyargs = ["-key", TLS_KEY] if have else ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
                                             "-keyout", key]
    try:
        r = run("openssl", "req", "-new", "-x509", *keyargs, "-days", "3650", "-subj", "/CN=%s" % socket.gethostname(),
                "-addext", "subjectAltName=" + ",".join(names), "-out", cert)
        if r.returncode:
            raise RuntimeError("cannot create the TLS certificate: %s" % r.stderr.strip())
        if not have:
            os.replace(key, TLS_KEY)
        os.replace(cert, TLS_CERT)
    finally:
        for f in (key, cert):
            if os.path.exists(f):
                os.remove(f)
    write_atomic(TLS_SELF, " ".join(names) + "\n")
    tls_permissions()
    log("tls: new self-signed certificate for %s" % ", ".join(n.split(":", 1)[1] for n in names))


def act_tls(form):
    """Use an uploaded certificate (PEM, may include the chain) and its unencrypted private key."""
    cert, key = form.get("cert", "").strip() + "\n", form.get("key", "").strip() + "\n"
    if "BEGIN CERTIFICATE" not in cert or "PRIVATE KEY" not in key:
        return ("err", "Paste the certificate (BEGIN CERTIFICATE...) and its private key (BEGIN ... PRIVATE KEY).")
    if "ENCRYPTED" in key:
        return ("err", "The private key is password-protected; export it without a password.")
    files = {}
    try:
        for name, text in (("crt", cert), ("key", key)):
            fd, files[name] = tempfile.mkstemp(prefix=".upload.", dir=TLS_DIR)
            with os.fdopen(fd, "w") as f:
                f.write(text)
        pub_c = run("openssl", "x509", "-in", files["crt"], "-noout", "-pubkey")
        pub_k = run("openssl", "pkey", "-in", files["key"], "-pubout", "-passin", "pass:")
        if pub_c.returncode or pub_k.returncode:
            return ("err", "That is not a valid PEM certificate and private key.")
        if pub_c.stdout.strip() != pub_k.stdout.strip():
            return ("err", "The private key does not belong to that certificate.")
        if run("openssl", "x509", "-in", files["crt"], "-noout", "-checkend", "0").returncode:
            return ("err", "That certificate has expired.")
        try:
            ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER).load_cert_chain(files["crt"], files["key"])
        except (ssl.SSLError, OSError) as e:
            return ("err", "The certificate can't be used: %s" % e)
        os.replace(files.pop("key"), TLS_KEY)
        os.replace(files.pop("crt"), TLS_CERT)
    finally:
        for f in files.values():
            os.remove(f)
    try:
        os.remove(TLS_SELF)
    except FileNotFoundError:
        pass
    write_atomic(TLS_UPLOADED, time.strftime("%Y-%m-%d %H:%M") + "\n")
    tls_permissions()
    log("tls: uploaded certificate in use")
    return ("ok", "Certificate installed. Reload the page; the browser now sees the new certificate.")


def act_tls_self():
    for f in (TLS_CERT, TLS_SELF, TLS_UPLOADED):
        try:
            os.remove(f)
        except FileNotFoundError:
            pass
    ensure_cert()
    return ("ok", "The device's own certificate is in use again (the browser warns about it once more).")


_cert_cache = {"mtime": None, "info": None}


def cert_info():
    """The certificate being served: kind, names, expiry, SHA-256 fingerprint and public-key pin."""
    try:
        mtime = os.path.getmtime(TLS_CERT)
    except OSError:
        return None
    if _cert_cache["mtime"] == mtime:
        return _cert_cache["info"]
    pem = read_text(TLS_CERT)
    try:
        der = ssl.PEM_cert_to_DER_cert(pem[:pem.index("-----END CERTIFICATE-----") + 25])
    except ValueError:
        return None
    fp = hashlib.sha256(der).hexdigest().upper()
    pub = subprocess.run(["openssl", "x509", "-in", TLS_CERT, "-noout", "-pubkey"], capture_output=True).stdout
    spki = subprocess.run(["openssl", "pkey", "-pubin", "-outform", "der"], input=pub, capture_output=True).stdout
    text = run("openssl", "x509", "-in", TLS_CERT, "-noout", "-enddate", "-ext", "subjectAltName").stdout
    end = re.search(r"notAfter=(.+)", text)
    names = re.findall(r"(?:DNS|IP Address):([^,\s]+)", text)
    info = {"self": os.path.exists(TLS_SELF), "names": names, "until": end.group(1).strip() if end else "?",
            "fingerprint": ":".join(fp[i:i + 2] for i in range(0, len(fp), 2)),
            "pin": base64.b64encode(hashlib.sha256(spki).digest()).decode() if spki else ""}
    _cert_cache.update(mtime=mtime, info=info)
    return info


def tls_context():
    """Front end: serve the broker's certificate, and pick up a new one when it changes."""
    for _ in range(60):  # the broker makes it at its first start
        if os.path.exists(TLS_CERT) and os.path.exists(TLS_KEY):
            break
        time.sleep(0.5)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(TLS_CERT, TLS_KEY)

    def reload():
        seen = (os.path.getmtime(TLS_CERT), os.path.getmtime(TLS_KEY))
        while True:
            time.sleep(10)
            try:
                now = (os.path.getmtime(TLS_CERT), os.path.getmtime(TLS_KEY))
                if now != seen:
                    ctx.load_cert_chain(TLS_CERT, TLS_KEY)  # new connections get it
                    seen = now
                    log("tls: certificate reloaded")
            except (OSError, ssl.SSLError):
                pass  # being replaced: next round
    threading.Thread(target=reload, daemon=True).start()
    return ctx
