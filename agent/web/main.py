"""PiNDI web administration: the front end, the broker, the configuration guard and the network log."""
import os
import sys
import threading

from .broker import broker_main
from .bt_remote import bt_main
from .config import HTTP_PORT, PORT, WEB_USER
from .guard import guard_main
from .handler import Handler
from .netlog import netlog_main
from .server import RedirectHandler, Server
from .tls import tls_context
from .traffic import TRAFFIC
from .util import log


def main():
    if "--broker" in sys.argv:
        return broker_main()
    if "--guard" in sys.argv:
        return guard_main(sys.argv[sys.argv.index("--guard") + 1:])
    if "--netlog" in sys.argv:
        return netlog_main()
    if "--bt-remote" in sys.argv:
        return bt_main()
    if os.geteuid() == 0:
        log("warning: the front end is running as root; it is meant to run as %s (pindi-web.service)" % WEB_USER)
    TRAFFIC.start()
    srv = Server(("", PORT), Handler, tls_context())
    if HTTP_PORT:
        threading.Thread(target=Server(("", HTTP_PORT), RedirectHandler).serve_forever, daemon=True).start()
    log("PiNDI web interface on https port %d%s" % (PORT, " (http %d redirects)" % HTTP_PORT if HTTP_PORT else ""))
    srv.serve_forever()
