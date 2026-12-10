"""The broker's server: root, no network, a local socket only the front end can use."""
import os
import pwd
import shutil
import socket
import socketserver
import struct
import threading
import time
import traceback

from .broker_client import recv_msg, send_msg
from .broker_ops import BROKER_MAX, BROKER_OPS
from .config import BROKER_DIR, BROKER_SOCK, CTL_DIR, WEB_USER
from .guard import guard_check
from .tls import ensure_cert
from .update import UPDATE_DIR, update_state
from .util import log


class BrokerHandler(socketserver.BaseRequestHandler):
    def handle(self):
        cred = self.request.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
        _pid, uid, _gid = struct.unpack("3i", cred)
        if uid not in self.server.allowed:
            return
        self.request.settimeout(120)
        try:
            msg = recv_msg(self.request, BROKER_MAX)
            fn = BROKER_OPS[msg.pop("op")]
        except (OSError, ValueError, KeyError, TypeError, ConnectionError):
            return
        try:
            result = fn(**msg)
        except TypeError:
            result = {"code": 400}
        except Exception:
            log("broker: %s" % traceback.format_exc())
            result = {"code": 500}
        try:
            send_msg(self.request, result)
        except OSError:
            pass


class BrokerServer(socketserver.ThreadingUnixStreamServer):
    daemon_threads = True


def broker_main():
    """Root, no network access (pindi-webd.service): serves the front end on BROKER_SOCK."""
    try:
        web = pwd.getpwnam(WEB_USER)
        allowed, gid = {0, web.pw_uid}, web.pw_gid
    except KeyError:
        allowed, gid = {0}, 0
    os.makedirs(BROKER_DIR, exist_ok=True)
    os.chown(BROKER_DIR, 0, gid)
    os.chmod(BROKER_DIR, 0o750)
    os.makedirs(CTL_DIR, exist_ok=True)
    os.chmod(CTL_DIR, 0o755)
    if update_state() != "running":
        shutil.rmtree(UPDATE_DIR, ignore_errors=True)  # an earlier update's unpacked files
    ensure_cert()

    def watch():  # a new address or host name: a certificate that matches it; damaged or foreign configuration
        while True:
            time.sleep(60)
            try:
                ensure_cert()
            except Exception as e:
                log("tls: %s" % e)
            try:
                # Not while an update installs (until its reboot): an older version's installer writes the boot
                # files without the guard's lock and copies, and they must not be put back underneath it.
                if update_state() not in ("running", "done"):
                    guard_check()
            except Exception as e:
                log("guard: %s" % e)
    threading.Thread(target=watch, daemon=True).start()
    try:
        os.remove(BROKER_SOCK)
    except FileNotFoundError:
        pass
    old = os.umask(0o117)
    srv = BrokerServer(BROKER_SOCK, BrokerHandler)
    os.umask(old)
    os.chown(BROKER_SOCK, 0, gid)
    srv.allowed = allowed
    log("PiNDI web broker on %s" % BROKER_SOCK)
    srv.serve_forever()
