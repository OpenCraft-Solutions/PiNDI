"""The page frame (header, styles, scripts) and the sign-in page."""
import html
import json
import re
import threading

from .hostname import device_name
from .tls import cert_info
from .util import esc, SERIAL


REQUEST = threading.local()  # this request's path prefix (set by the handler: one thread per request)


def set_prefix(value):
    """X-Forwarded-Prefix, from a proxy that serves this device under a path (the endpoint manager's /d/<id>):
    the pages' links are relative to it. Anything but a plain path is ignored."""
    value = (value or "").strip().rstrip("/")
    REQUEST.prefix = value if re.match(r"^(/[A-Za-z0-9._~-]+){1,4}$", value) else ""


def prefix():
    return getattr(REQUEST, "prefix", "")


def page(title, body, user=None, csrf=None, script="", wide=False):
    who = ""
    if user and prefix():  # in the endpoint manager, signed in by it: back to its device list
        who = '<div class="who"><a class="button small secondary" href="/">&lsaquo; All devices</a></div>'
    elif user:
        who = ('<div class="who">%s &middot; <form class="inline" method="post" action="logout">'
               '<input type="hidden" name="csrf" value="%s"><button class="small secondary">Log out</button>'
               '</form></div>' % (html.escape(user), csrf))
    # The device name in the tab title and header: with many units open, tabs are told apart.
    name = device_name()
    # Links are relative to <base>: / here, the proxy's prefix through the endpoint manager.
    return ("<!doctype html><html lang=en><head><meta charset=utf-8><base href='%s/'>"
            "<meta name=viewport content='width=device-width,initial-scale=1,viewport-fit=cover'>"
            "<meta name=theme-color content='#0b0f14'><meta name=mobile-web-app-capable content=yes>"
            "<meta name=apple-mobile-web-app-capable content=yes>"
            "<meta name=apple-mobile-web-app-status-bar-style content=black-translucent>"
            "<link rel=manifest href=manifest.webmanifest>"
            "<title>%s</title><link rel=icon href=favicon.svg type='image/svg+xml'>"
            "<link rel=stylesheet href=style.css></head><body>"
            "<header><h1>Pi<span>NDI</span> <small class=device>%s</small></h1>%s</header><main%s>%s</main>"
            "<script src=app.js></script>%s</body></html>") % (
        html.escape(prefix(), quote=True),
        html.escape("PiNDI · %s" % title if name.lower() == "pindi" else
                    "%s · %s" % (name, title) if title != "PiNDI" else "%s · PiNDI" % name),
        "" if name.lower() == "pindi" else html.escape(name), who, " class=wide" if wide else "", body,
        "<script src=%s></script>" % script if script else "")


def manifest():
    """The web app manifest: on a phone's home screen the device opens like an app, under its own name."""
    name = device_name()
    return json.dumps({"name": "PiNDI" if name.lower() == "pindi" else "PiNDI %s" % name, "short_name": name[:12],
                       "start_url": "/", "scope": "/", "display": "standalone", "background_color": "#0b0f14",
                       "theme_color": "#0b0f14",
                       "icons": [{"src": "/favicon.svg", "sizes": "any", "type": "image/svg+xml"}]})


# Pages a sign-in may return to (else the dashboard): nothing given by a link elsewhere
LOGIN_NEXT = ("/mixer", "/remote/mixer") + tuple("/remote/%d" % n for n in range(1, 10))


def login_page(error="", next_page=""):
    err = '<div class="msg err">%s</div>' % esc(error) if error else ""
    nxt = '<input type="hidden" name="next" value="%s">' % esc(next_page) if next_page in LOGIN_NEXT else ""
    body = ('<div class="login card"><h2>Sign in</h2>%s<form method="post" action="login">%s'
            '<label>User</label><input type="text" name="user" autocomplete="username" autofocus required>'
            '<label>Password</label><input type="password" name="password" autocomplete="current-password" required>'
            '<button>Sign in</button></form>'
            '<p class="hint">%s &middot; serial %s</p></div>' % (err, nxt, esc(device_name()), esc(SERIAL)))
    return page("Sign in", body)


def certificate_html(hidden):
    """Device settings: the HTTPS certificate, how to check it, and uploading one's own."""
    c = cert_info()
    if not c:
        return ""
    back = ('<form class="inline" method="post" action="tls/self" data-confirm="Go back to the device\'s own '
            'certificate?">%s<button class="secondary">Use the device\'s own certificate</button></form>' % hidden
            if not c["self"] else "")
    return (
        '<summary><h2>HTTPS certificate</h2></summary><dl><dt>Certificate</dt><dd>%s</dd><dt>For</dt><dd>%s</dd>'
        '<dt>Valid until</dt><dd>%s</dd><dt>SHA-256 fingerprint</dt><dd><code>%s</code></dd>'
        '<dt>Public-key pin</dt><dd><code>sha256//%s</code></dd></dl>'
        '<details class="more"><summary>More info</summary><p class="hint">%s To make sure a client talks to '
        'this device and not an impostor, compare the fingerprint with what the browser shows, or pin the key: '
        '<code>curl --pinnedpubkey sha256//%s -k https://...</code> (the connection is refused if the key differs, '
        'even with <code>-k</code>).</p></details>'
        '<details class="cfg" id="tls-own"><summary>Install your own certificate</summary>'
        '<form method="post" action="tls">%s<div class="row"><div><label>Your own certificate (PEM, with any '
        'intermediate certificates)</label><textarea name="cert" rows="4" placeholder="-----BEGIN CERTIFICATE-----"'
        '></textarea></div><div><label>Its private key (PEM, not password-protected)</label><textarea name="key" '
        'rows="4" placeholder="-----BEGIN PRIVATE KEY-----"></textarea></div></div><p class="hint">From your '
        'organisation\'s certificate authority, for this device\'s name or address: browsers that trust that '
        'authority then show no warning.</p><button class="secondary">Install certificate</button></form></details>'
        '%s' %
        ("Uploaded" if not c["self"] else "This device's own (self-signed); made again when its name or address "
         "changes", esc(", ".join(c["names"]) or "-"), esc(c["until"]), esc(c["fingerprint"]), esc(c["pin"]),
         "Browsers warn about a self-signed certificate until it is accepted." if c["self"] else "",
         esc(c["pin"]), hidden, back))
