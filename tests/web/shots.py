"""Screenshots of the web interface on 127.0.0.1:PORT, for looking at the layout (not a test): every tab of the
dashboard and the mixer page, then the endpoint manager's pages (with this device added), at phone and desktop widths,
into $SHOTS (default /out/shots). Run by tests/shots.sh."""
import json
import os
import subprocess
import sys
import time
import urllib.request

from playwright.sync_api import sync_playwright

PORT = int(sys.argv[1])
OUT = os.environ.get("SHOTS", "/out/shots")
BASE = "https://127.0.0.1:%d" % PORT
SIZES = {"phone": (390, 844), "desktop": (1280, 900)}
TABS = [t for t in os.environ.get("SHOT_TABS", "").split(",") if t]

os.makedirs(OUT, exist_ok=True)
with sync_playwright() as p:
    browser = p.chromium.launch()
    for kind, (w, h) in SIZES.items():
        ctx = browser.new_context(viewport={"width": w, "height": h}, ignore_https_errors=True,
                                  device_scale_factor=1, is_mobile=kind == "phone", has_touch=kind == "phone")
        page = ctx.new_page()
        for _ in range(60):  # until the server answers
            try:
                page.goto(BASE + "/login")
                break
            except Exception:
                page.wait_for_timeout(500)
        page.screenshot(path="%s/%s-login.png" % (OUT, kind))
        page.fill("input[name=user]", "admin")
        page.fill("input[name=password]", "Test-pass-1")
        page.click("form[action='login'] button")
        page.wait_for_load_state("networkidle")
        tabs = TABS or page.eval_on_selector_all("[data-tab]", "els => els.map(e => e.dataset.tab)")
        for t in dict.fromkeys(tabs):
            page.goto(BASE + "/#" + t)
            page.wait_for_timeout(400)
            page.screenshot(path="%s/%s-%s.png" % (OUT, kind, t), full_page=True)
        page.goto(BASE + "/mixer")
        page.wait_for_timeout(400)
        page.screenshot(path="%s/%s-mixer-page.png" % (OUT, kind), full_page=True)
        page.goto(BASE + "/remote/mixer")
        page.wait_for_timeout(400)
        page.screenshot(path="%s/%s-mixer-remote.png" % (OUT, kind))
        ctx.close()

    # The endpoint manager, with this device: its pages, and the device's dashboard opened through it.
    manager = subprocess.Popen([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..",
                                                             "endpoint-manager", "manager.py"),
                                "--port", "8091", "--data", "/tmp/shots-manager"], stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)
    MGR = "http://127.0.0.1:8091"
    opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor())

    def post(path, body):
        r = urllib.request.Request(MGR + path, json.dumps(body).encode(),
                                   {"Content-Type": "application/json", "X-PiNDI-Manager": "1"})
        return json.loads(opener.open(r, timeout=30).read())
    for _ in range(60):
        try:
            post("/api/login", {"user": "pindi", "password": "pindi"})
            break
        except OSError:
            time.sleep(0.5)
    dev = post("/api/devices", {"address": "127.0.0.1:%d" % PORT, "user": "admin", "password": "Test-pass-1"})["id"]
    for kind, (w, h) in SIZES.items():
        ctx = browser.new_context(viewport={"width": w, "height": h}, device_scale_factor=1,
                                  is_mobile=kind == "phone", has_touch=kind == "phone")
        page = ctx.new_page()
        page.goto(MGR + "/")
        page.fill("#login-form input[name=password]", "pindi")
        page.click("#login-form button")
        page.wait_for_timeout(1500)
        for t in ("devices", "monitor", "matrix", "admin"):
            page.goto(MGR + "/#" + t)
            page.wait_for_timeout(1500)
            page.screenshot(path="%s/manager-%s-%s.png" % (OUT, kind, t), full_page=True)
        page.goto(MGR + "/d/%s/#outputs" % dev)
        page.wait_for_timeout(800)
        page.screenshot(path="%s/manager-%s-device.png" % (OUT, kind), full_page=True)
        ctx.close()
    manager.terminate()
    browser.close()
print("shots in %s" % OUT)
