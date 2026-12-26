"""The endpoint manager against the fake device (tests/web/run.sh starts both): sign in, add the device, open its pages
through the manager (signed in by it), send one of its forms there, change a setting on it in bulk. Exits 1 on
anything unexpected."""
import http.client
import json
import re
import ssl
import sys
import time
import urllib.parse

PORT, DEVICE = int(sys.argv[1]), sys.argv[2]  # the manager's port; the device's address (host:port)
cookie = {}
failures = []


def expect(what, ok):
    if not ok:
        failures.append(what)
        print("FAIL:", what)


def req(method, path, body=None, headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
    h = dict(headers or {})
    if cookie:
        h["Cookie"] = "; ".join("%s=%s" % kv for kv in cookie.items())
    if isinstance(body, dict) and h.get("Content-Type") != "application/x-www-form-urlencoded":
        body = json.dumps(body)
        h.update({"Content-Type": "application/json", "X-PiNDI-Manager": "1"})
    elif isinstance(body, dict):
        body = urllib.parse.urlencode(body)
    conn.request(method, path, body=body, headers=h)
    r = conn.getresponse()
    data = r.read()
    for k, v in r.getheaders():
        if k.lower() == "set-cookie":
            name, _, val = v.split(";")[0].partition("=")
            if val:
                cookie[name] = val
    return r.status, {k.lower(): v for k, v in r.getheaders()}, data


def api(method, path, body=None):
    st, _, data = req(method, path, body)
    return st, json.loads(data or b"{}")


for _ in range(60):
    try:
        req("GET", "/")
        break
    except OSError:
        time.sleep(0.5)
st, h, _ = req("GET", "/manifest.webmanifest")
expect("the manager's manifest: %d %s" % (st, h.get("content-type")),
       st == 200 and h.get("content-type", "").startswith("application/manifest+json"))
st, _ = api("POST", "/api/login", {"user": "pindi", "password": "pindi"})
expect("manager sign-in: %d" % st, st == 200)
st, r = api("POST", "/api/devices", {"address": DEVICE, "user": "admin", "password": "Test-pass-1"})
expect("adding the device: %d %s" % (st, r), st == 200 and r.get("id"))
dev = r.get("id", "")
prefix = "/d/%s" % dev

# The device's pages through the manager, signed in by it
st, h, _ = req("GET", prefix)
expect("%s goes to %s/: %d %s" % (prefix, prefix, st, h.get("location")), st == 303 and h.get("location") == prefix + "/")
st, h, body = req("GET", prefix + "/")
page = body.decode("utf-8", "replace")
expect("the device's dashboard through the manager: %d" % st,
       st == 200 and "<base href='%s/'>" % prefix in page and "All devices" in page and "Screens" in page)
expect("no device cookie reaches the browser", "pindi_session" not in cookie)
for path, kind in (("/style.css", "text/css"), ("/app.js", "application/javascript"), ("/api/status", "application/json")):
    st, h, _ = req("GET", prefix + path)
    expect("%s%s: %d %s" % (prefix, path, st, h.get("content-type")), st == 200 and h.get("content-type", "").startswith(kind))
csrf = re.search(r'name="csrf" value="([^"]+)"', page)
csrf = csrf.group(1) if csrf else ""
st, h, _ = req("POST", prefix + "/output/source", {"csrf": csrf, "n": "1", "pick": "\tCAM 5"},
               {"Content-Type": "application/x-www-form-urlencoded"})
expect("a form through the manager: %d %s" % (st, h.get("location")), st == 303 and h.get("location") == prefix + "/")
page = req("GET", prefix + "/")[2].decode("utf-8", "replace")
expect("... and the device's message after it", re.search(r'<div class="msg ok">Output 1 is switching to CAM 5', page))
st, h, _ = req("POST", prefix + "/output/source", {"csrf": "wrong", "n": "1", "pick": "\tCAM 6"},
               {"Content-Type": "application/x-www-form-urlencoded"})
expect("the device's CSRF check still applies: %d %s" % (st, h.get("location")),
       st == 303 and "CAM 6" not in req("GET", prefix + "/")[2].decode("utf-8", "replace"))
saved = dict(cookie)
cookie.clear()
st, h, _ = req("GET", prefix + "/")
expect("not signed in to the manager: no device page (%d %s)" % (st, h.get("location")),
       st == 303 and h.get("location") == "/")
cookie.update(saved)

# A setting on several devices at once
st, r = api("POST", "/api/settings", {"ids": [dev], "settings": {"reboot_at": "05:15", "splash_info": False}})
expect("bulk settings: %d %s" % (st, r), st == 202)
action = {}
for _ in range(40):
    _, state = api("GET", "/api/state")
    action = next((d.get("action") or {} for d in state.get("devices", []) if d["id"] == dev), {})
    if action.get("state") in ("ok", "failed"):
        break
    time.sleep(0.5)
expect("bulk settings on the device: %s" % action, action.get("action") == "settings" and action.get("state") == "ok")
for action, want in (("screens_off", "off"), ("screens_on", "on")):
    st, r = api("POST", "/api/bulk", {"action": action, "ids": [dev]})
    expect("%s: %d %s" % (action, st, r), st == 202)
    action_state, power = {}, []
    for _ in range(40):
        _, state = api("GET", "/api/state")
        d = next((d for d in state.get("devices", []) if d["id"] == dev), {})
        action_state = d.get("action") or {}
        power = [o.get("display", {}).get("power") for o in (d.get("status") or {}).get("outputs", [])]
        if action_state.get("action") == action and action_state.get("state") in ("ok", "failed") and \
                set(power) == {want}:
            break
        time.sleep(0.5)
    expect("%s on the device: %s %s" % (action, action_state, power),
           action_state.get("action") == action and action_state.get("state") == "ok" and set(power) == {want})
st, r = api("POST", "/api/settings", {"ids": [dev], "settings": {"name": "Everyone"}})
expect("bulk settings refuse the device name: %d %s" % (st, r), st == 400)
_, r = api("GET", "/api/updates")
expect("pre-releases are left out by default: %s" % r.get("settings"), r.get("settings", {}).get("prerelease") is False)
st, r = api("POST", "/api/updates/settings", {"repo": "", "branch": "", "prerelease": True})
expect("include pre-releases: %d %s" % (st, r), st == 200 and r["settings"]["prerelease"] is True)
_, r = api("GET", "/api/updates")
expect("the pre-release setting is kept: %s" % r.get("settings"), r.get("settings", {}).get("prerelease") is True)
st, r = api("POST", "/api/updates/settings", {"repo": "", "branch": ""})
expect("pre-releases left out again: %d %s" % (st, r), st == 200 and r["settings"]["prerelease"] is False)
st, _ = api("POST", "/api/logout", {})

print("manager: %d failure%s" % (len(failures), "" if len(failures) == 1 else "s"))
sys.exit(1 if failures else 0)
