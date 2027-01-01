"""The front end's HTTP handler: pages, forms and uploads, every change asked of the broker."""
import base64
import http.cookies
import http.server
import json
import os
import re
import time
import urllib.parse

from .api import api_status
from .backup import backup_json
from .broker_client import broker
from .cec import cec_status
from .config import BODY_MAX, REQUEST_TIMEOUT, RUN_DIR, WEB_RUN
from .dashboard import dashboard
from .device import device_settings
from .env import read_env
from .health import health
from .inputs import configured_inputs
from .logs import diagnostics_text, logs_page
from .mixer import mixer_state
from .mixer_page import mixer_page
from .mixer_remote import mixer_remote_manifest, mixer_remote_page
from .remote_page import remote_manifest, remote_page, remote_state
from .network import live_network
from .outputs import outputs
from .pages import LOGIN_NEXT, login_page, manifest, page, set_prefix
from .recording import recording
from .static import (CSS, FAVICON, JS, MIXER_JS, MIXER_REMOTE_CSS, MIXER_REMOTE_JS, REMOTE_CSS,
                     REMOTE_JS)
from .traffic import TRAFFIC
from .update import os_update_page, UPDATE_LOG, UPDATE_MAX, update_page, update_state
from .util import read_kv, read_text, SERIAL


class Handler(http.server.BaseHTTPRequestHandler):
    server_version = "PiNDI"
    sys_version = ""
    timeout = REQUEST_TIMEOUT

    def log_message(self, fmt, *args):
        pass

    # --- plumbing
    def cookie_token(self):
        try:
            c = http.cookies.SimpleCookie(self.headers.get("Cookie", ""))
        except http.cookies.CookieError:
            return None
        return c["pindi_session"].value if "pindi_session" in c else None

    def session(self, **opts):
        token = self.cookie_token()
        return broker("session", token=token, **opts) if token else None

    def given_token(self):
        given = self.headers.get("X-API-Key", "")
        auth = self.headers.get("Authorization", "")
        if auth.lower().startswith("bearer "):
            given = auth[7:].strip()
        return given

    def send(self, code, body, ctype="text/html; charset=utf-8", headers=()):
        data = body.encode() if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy", "default-src 'self'")
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def redirect(self, where, headers=()):
        self.send_response(303)
        self.send_header("Location", where)
        self.send_header("Content-Length", "0")
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers()

    def unavailable(self):
        return self.send(503, "The web interface's broker (pindi-webd) is not running.", "text/plain")

    def body(self, limit=BODY_MAX):
        """The request body, or None (and an error sent) when its length is missing, invalid or over limit.
        The connection's timeout bounds how long a slow sender can take."""
        length = self.headers.get("Content-Length", "0").strip()
        if not length.isdigit():  # also refuses negative lengths, which would read until the client closes
            self.send(400, "Bad Content-Length", "text/plain")
            return None
        if int(length) > limit:
            self.send(413, "Request too large", "text/plain")
            return None
        try:
            return self.rfile.read(int(length))
        except OSError:  # timed out or dropped
            self.close_connection = True
            return None

    def thumb(self, name):
        """An output's picture (name out<n>, from the player) or an input's (in<n>, from the sender). Asking for it
        keeps it being made (for 15 s); the first request may find none yet."""
        req = "%s/%s.thumbreq" % (WEB_RUN, name)
        try:
            with open(req, "a"):
                os.utime(req)
            with open("%s/%s.jpg" % (RUN_DIR, name), "rb") as f:
                return self.send(200, f.read(), "image/jpeg")
        except OSError:
            return self.send(404, "", "text/plain")

    def sdp(self, n):
        """Input n's session description (H.264 RTP), written by the sender with the first keyframe."""
        try:
            with open("%s/in%d.sdp" % (RUN_DIR, n), "rb") as f:
                return self.send(200, f.read(), "application/sdp", [
                    ("Content-Disposition", 'attachment; filename="pindi-%s-in%d.sdp"' % (SERIAL, n))])
        except OSError:
            return self.send(404, "No SDP file: input %d isn't sending H.264 RTP (yet)." % n, "text/plain")

    def api_data(self, raw):
        """An API request body (JSON or form data) as a dict, or None (and a 400 sent)."""
        raw = raw.decode("utf-8", "replace")
        try:
            data = json.loads(raw) if raw.strip().startswith("{") else {
                k: v[0] for k, v in urllib.parse.parse_qs(raw, keep_blank_values=True).items()}
        except ValueError:
            self.send(400, json.dumps({"error": "body must be JSON or form data"}), "application/json")
            return None
        return data if isinstance(data, dict) else {}

    def form(self, limit=BODY_MAX):
        raw = self.body(limit)
        if raw is None:
            return None
        return {k: v[0] for k, v in urllib.parse.parse_qs(raw.decode("utf-8", "replace"),
                                                           keep_blank_values=True).items()}

    # --- routes
    def do_GET(self):
        path = urllib.parse.urlparse(self.path).path
        set_prefix(self.headers.get("X-Forwarded-Prefix"))
        if path == "/style.css":
            return self.send(200, CSS, "text/css")
        if path == "/app.js":
            return self.send(200, JS, "application/javascript")
        if path == "/mixer.js":
            return self.send(200, MIXER_JS, "application/javascript")
        if path in ("/favicon.svg", "/favicon.ico"):
            return self.send(200, FAVICON, "image/svg+xml")
        if path == "/manifest.webmanifest":  # "Add to Home Screen": opens like an app, without the browser's bars
            return self.send(200, manifest(), "application/manifest+json")
        if path == "/remote.css":
            return self.send(200, REMOTE_CSS, "text/css")
        if path == "/remote.js":
            return self.send(200, REMOTE_JS, "application/javascript")
        if path == "/mixer-remote.css":
            return self.send(200, MIXER_REMOTE_CSS, "text/css")
        if path == "/mixer-remote.js":
            return self.send(200, MIXER_REMOTE_JS, "application/javascript")
        if path == "/remote/mixer.webmanifest":
            return self.send(200, mixer_remote_manifest(), "application/manifest+json")
        m = re.match(r"^/remote/(\d)\.webmanifest$", path)  # (fetched without the session cookie)
        if m:
            return self.send(200, remote_manifest(int(m.group(1))), "application/manifest+json")
        if path.startswith("/api/v1/"):
            if not broker("api_auth", token=self.given_token(), ip=self.client_address[0]):
                return self.send(401, json.dumps({"error": "missing or wrong API token"}), "application/json")
            if path == "/api/v1/status":
                return self.send(200, json.dumps(api_status(), indent=1), "application/json")
            if path == "/api/v1/settings":
                return self.send(200, json.dumps(device_settings(), indent=1), "application/json")
            if path == "/api/v1/update":
                return self.send(200, json.dumps({"state": update_state(), "log": read_text(UPDATE_LOG)[-20000:]}),
                                 "application/json")
            m = re.match(r"^/api/v1/outputs/(\d)/thumb\.jpg$", path)
            if m:
                return self.thumb("out" + m.group(1))
            m = re.match(r"^/api/v1/inputs/(\d)/stream\.sdp$", path)
            if m:
                return self.sdp(int(m.group(1)))
            return self.send(404, json.dumps({"error": "unknown endpoint"}), "application/json")
        s = self.session(pop_flash=path == "/", with_secrets=path in ("/", "/diagnostics"))
        if path == "/login":
            nxt = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query).get("next", [""])[0]
            return self.redirect(nxt if s and nxt in LOGIN_NEXT else "/") if s else self.send(200, login_page("", nxt))
        if not s:
            if path in LOGIN_NEXT:
                return self.redirect("/login?next=" + urllib.parse.quote(path))
            return self.redirect("/login") if path == "/" else self.send(401, "Unauthorized", "text/plain")
        if path == "/":
            return self.send(200, dashboard(s))
        if path == "/mixer":
            return self.send(200, mixer_page(s))
        if path == "/mixer/state":
            return self.send(200, json.dumps(mixer_state()), "application/json")
        if path == "/remote/mixer":
            return self.send(200, mixer_remote_page(s))
        m = re.match(r"^/remote/(\d)$", path)
        if m:
            return self.send(200, remote_page(int(m.group(1)), s))
        m = re.match(r"^/remote/(\d)/state$", path)
        if m:
            return self.send(200, json.dumps(remote_state(int(m.group(1)))), "application/json")
        if path == "/logs":
            return self.send(200, logs_page(s, urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)))
        if path == "/os-update":
            return self.send(200, os_update_page(s))
        if path == "/update":
            return self.send(200, update_page(s))
        if path == "/update/log":
            return self.send(200, json.dumps({"state": update_state(), "log": read_text(UPDATE_LOG)[-20000:]}),
                             "application/json")
        m = re.match(r"^/thumb/(\d|in\d)\.jpg$", path)
        if m:
            return self.thumb(m.group(1) if m.group(1).startswith("in") else "out" + m.group(1))
        m = re.match(r"^/in(\d)\.sdp$", path)
        if m:
            return self.sdp(int(m.group(1)))
        stamp = time.strftime("%Y%m%d-%H%M")
        if path == "/diagnostics":
            return self.send(200, diagnostics_text(s["secrets"]["wifi"]), "text/plain; charset=utf-8", [
                ("Content-Disposition", 'attachment; filename="pindi-%s-diagnostics-%s.txt"' % (SERIAL, stamp))])
        if path == "/backup":
            return self.send(200, backup_json(), "application/json", [
                ("Content-Disposition", 'attachment; filename="pindi-%s-settings-%s.json"' % (SERIAL, stamp))])
        if path == "/api/status":
            st = {"ip": live_network()["address"], "rollback": s["net"], "net": TRAFFIC.text()}
            st["health"], st["power"] = health()
            for o in outputs():
                for k in ("state", "target", "source", "video", "shown", "format", "audio", "latency"):
                    st["out%d.%s" % (o["n"], k)] = o[k]
                if o["cec_remote"] and o["enabled"]:  # the remote's state; seq, key and name for Learn
                    c = cec_status(o["n"])
                    st["out%d.cec" % o["n"]] = c["text"]
                    for f in ("seq", "key", "name"):
                        st["out%d.cec_%s" % (o["n"], f)] = c[f]
                if o["overlay"]:
                    st["out%d.overlay" % o["n"]] = o["overlay_state"]
            # Status files only: cheap enough to poll (no device enumeration).
            for n, conf in configured_inputs(read_env()).items():
                if conf.get("ENABLED") == "1":
                    st["in%d.state" % n] = read_kv("%s/in%d.status" % (RUN_DIR, n)).get("state", "starting")
            rec = recording()
            st["rec.state"], st["rec.drive"] = rec["state"], rec["drive_text"]
            for i in rec["inputs"]:
                st["in%d.rec" % i["slot"]] = i["state"]
            return self.send(200, json.dumps(st), "application/json")
        self.send(404, "Not found", "text/plain")

    def do_POST(self):
        path = urllib.parse.urlparse(self.path).path
        set_prefix(self.headers.get("X-Forwarded-Prefix"))
        if path == "/api/v1/token":  # the one API request without a token: a sign-in instead
            raw = self.body()
            data = None if raw is None else self.api_data(raw)
            if data is None:
                return
            r = broker("api_login", user=str(data.get("user", "")), password=str(data.get("password", "")),
                       ip=self.client_address[0])
            if not r:
                return self.send(503, json.dumps({"error": "broker not running"}), "application/json")
            return self.send(r[0], json.dumps(r[1]), "application/json")
        if path.startswith("/api/v1/"):
            token, ip = self.given_token(), self.client_address[0]
            if not broker("api_auth", token=token, ip=ip):  # before reading the body
                return self.send(401, json.dumps({"error": "missing or wrong API token"}), "application/json")
            if path == "/api/v1/update":
                # The package itself is the body (application/octet-stream); ?downgrade=1 allows older versions.
                raw = self.body(UPDATE_MAX)
                if raw is None:
                    return
                query = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
                data = {"package": base64.b64encode(raw).decode(), "downgrade": query.get("downgrade", [""])[0]}
            else:
                raw = self.body()
                data = None if raw is None else self.api_data(raw)
                if data is None:
                    return
            r = broker("api_post", token=token, ip=ip, path=path, data=data)
            if not r:
                return self.send(503, json.dumps({"error": "broker not running"}), "application/json")
            return self.send(r[0], json.dumps(r[1]), "application/json")
        if path == "/update" and not self.session():
            return self.redirect("/login")  # the one large body: only read for a signed-in user
        form = self.form(UPDATE_MAX * 4 // 3 + BODY_MAX if path == "/update" else BODY_MAX)
        if form is None:
            return
        if path == "/login":
            r = broker("login", user=form.get("user", ""), password=form.get("password", ""),
                       ip=self.client_address[0])
            if r is None:
                return self.unavailable()
            nxt = form.get("next", "")
            if "token" in r:
                return self.redirect(nxt if nxt in LOGIN_NEXT else "/", [(
                    "Set-Cookie", "pindi_session=%s; Path=/; Secure; HttpOnly; SameSite=Strict" % r["token"])])
            return self.send(r.get("code", 401), login_page(r.get("error", ""), nxt))
        r = broker("action", token=self.cookie_token() or "", csrf=form.pop("csrf", ""), path=path, form=form)
        if r is None:
            return self.unavailable()
        if r.get("login"):
            return self.redirect("/login")
        if r.get("logout"):
            return self.redirect("/login", [("Set-Cookie", "pindi_session=; Path=/; Secure; Max-Age=0")])
        if "json" in r:  # the mixer's control page: an answer for its script, not a page
            return self.send(r.get("code", 200), json.dumps(r["json"]), "application/json")
        if r.get("page") == "reboot":
            return self.send(200, page("PiNDI", '<div class="card"><h2>Rebooting&hellip;</h2>'
                                                 '<p>The device will be back in about 20 seconds.</p></div>'))
        if "redirect" in r:
            return self.redirect(r["redirect"])
        self.send(r.get("code", 404), "Not found", "text/plain")
