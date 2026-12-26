#!/usr/bin/python3
"""PiNDI web administration: starts the web interface, whose code is the package in web/.

  pindi-web.py                the front end (pindi-web.service)
  pindi-web.py --broker       the broker, which makes every change (pindi-webd.service)
  pindi-web.py --guard ARGS   the configuration guard (pindi-guard.service, install.sh)
  pindi-web.py --netlog       the network log (pindi-netlog.service)
  pindi-web.py --bt-remote    the Bluetooth remote (pindi-bt-remote.service)

install.sh puts the package in a folder of its own, named after its contents, and sets WEB_DIR below to it:
an update or a power cut then never leaves old and new modules mixed. This file is replaced last, atomically.
"""
import os
import sys

WEB_DIR = "."  # the folder, next to this file, that holds the package web/ (set by install.sh)

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), WEB_DIR))

from web.main import main  # noqa: E402 (after the path is set)

if __name__ == "__main__":
    sys.exit(main())
