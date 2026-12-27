"""What the broker (root) does when asked: sign-in, sessions, and every change to the device."""
import os
import secrets
import time

from .act_mixer import act_mixer, act_mixer_set
from .act_outgoing import act_outgoing
from .act_tally import act_tally
from .act_output import act_output, act_output_source
from .act_wifi import act_wifi
from .api import act_api_token, api_post, api_token, API_TOKEN_FILE, API_TOKEN_NOTE
from .backup import act_reset, act_restore
from .cec import act_cec_learn, act_cec_remote
from .remote_page import act_remote_key, act_remote_tv
from .config import BODY_MAX
from .csi import act_csi
from .device import act_device
from .guard_store import GuardError
from .lockout import ADDRESS_LOCK, LOGIN_LOCK, WELL_KNOWN_PASSWORDS
from .network import act_network, NET
from .pam import admin_user, check_password, is_admin
from .password import act_password
from .recording import act_eject, act_recording
from .schedule import act_os_update_now, os_update_overdue, OS_UPDATE_OVERDUE_DAYS
from .services import restart_media
from .sessions import SESSIONS
from .remote_source import act_bt_forget, act_bt_pair, act_remote_test
from .switches import act_display, act_identify
from .tls import act_tls, act_tls_self
from .update import act_update, UPDATE_MAX
from .util import later, log, read_text, run, write_atomic
from .wifi import read_wifi_config, wifi_enabled, wifi_scan


BROKER_MAX = UPDATE_MAX * 4 // 3 + 4 * BODY_MAX  # an update package is the largest request


_api_fail_logged = {}


def token_ok(given):
    return isinstance(given, str) and bool(given) and secrets.compare_digest(given.encode(), api_token().encode())


def api_failure(ip):
    """Wrong API token: slowed down (and logged at most once a minute per address), never locked out."""
    now = time.time()
    if now - _api_fail_logged.get(ip, 0) > 60:
        _api_fail_logged[ip] = now
        log("api: wrong or missing token from %s" % ip)
    time.sleep(1)


def check_login(user, password, ip):
    """None for an administrator's right user and password, else {"code", "error"} (lockouts counted)."""
    key = (str(ip), user.lower())
    wait = max(LOGIN_LOCK.blocked(key), ADDRESS_LOCK.blocked(key[0]))
    if wait:
        log("login refused: %s from %s is locked out for %d s" % (user, ip, wait))
        return {"code": 429, "error": "Too many failed sign-ins. Try again in %d minute%s." %
                ((wait + 59) // 60, "" if wait <= 60 else "s")}
    if user and len(user) <= 64 and is_admin(user) and check_password(user, password):
        LOGIN_LOCK.success(key)
        return None
    LOGIN_LOCK.failure(key)
    ADDRESS_LOCK.failure(key[0])
    log("login failed: %r from %s" % (user[:64], ip))
    time.sleep(2)
    return {"code": 401, "error": "Wrong user or password, or the user is not an administrator."}


def op_login(user="", password="", ip=""):
    user, password = str(user).strip(), str(password)
    err = check_login(user, password, ip)
    if err:
        return err
    token = SESSIONS.create(user)
    notes = []
    if password in WELL_KNOWN_PASSWORDS:
        notes.append("You signed in with a well-known default password. Please change it under System, Password.")
    if os_update_overdue():
        notes.append("No operating-system updates have been installed for over %d days: install them "
                     "(System) or set a daily time (Device settings)." % OS_UPDATE_OVERDUE_DAYS)
    if notes:
        SESSIONS.get(token)["flash"] = ("warn", " ".join(notes))
    log("login: %s from %s" % (user, ip))
    return {"token": token}


def op_api_login(user="", password="", ip=""):
    """POST /api/v1/token: an administrator's user and password give the API token (the endpoint manager adds
    devices this way, so nobody copies tokens by hand). Same lockouts as signing in."""
    user, password = str(user).strip(), str(password)
    err = check_login(user, password, ip)
    if err:
        return [err["code"], {"error": err["error"]}]
    log("api: token given to %s from %s" % (user, ip))
    return [200, {"token": api_token()}]


def op_session(token="", pop_flash=False, with_secrets=False):
    s = SESSIONS.get(token)
    if not s:
        return None
    out = {"user": s["user"], "csrf": s["csrf"], "net": NET.seconds_left() if NET.pending() else None}
    if pop_flash:
        out["flash"], s["flash"] = s["flash"], None
    if with_secrets:
        wifi = read_wifi_config()
        out["secrets"] = {"api_token": api_token(), "token_note": read_text(API_TOKEN_NOTE).strip(),
                          "wifi": {"ssid": wifi["ssid"], "psk": bool(wifi["psk"]), "country": wifi["country"]},
                          "ssids": wifi_scan() if wifi_enabled() else []}
    return out


def op_logout(token=""):
    SESSIONS.drop(token)
    return {}


def _restart(s):
    log("video restart requested by %s" % s["user"])
    later(0.5, restart_media)
    return ("ok", "Video and outgoing streams are restarting.")


def _reboot(s):
    log("reboot requested by %s" % s["user"])
    later(1, run, "systemctl", "reboot")
    return {"page": "reboot"}


def _network_confirm(s):
    NET.confirm()
    return ("ok", "Network settings kept.")


def _network_revert(s):
    NET.revert()
    return ("ok", "Previous network settings restored.")


ACTIONS = {
    "/output": lambda s, f: act_output(f), "/outgoing": lambda s, f: act_outgoing(f),
    "/tally": lambda s, f: act_tally(f),
    "/csi": lambda s, f: act_csi(f), "/network": lambda s, f: act_network(f), "/wifi": lambda s, f: act_wifi(f),
    "/network/confirm": lambda s, f: _network_confirm(s), "/network/revert": lambda s, f: _network_revert(s),
    "/password": act_password, "/device": lambda s, f: act_device(f), "/restore": lambda s, f: act_restore(f),
    "/reset": lambda s, f: act_reset(), "/identify": lambda s, f: act_identify(f),
    "/display": lambda s, f: act_display(f),
    "/bt/pair": lambda s, f: act_bt_pair(f), "/bt/forget": lambda s, f: act_bt_forget(f),
    "/remote/test": lambda s, f: act_remote_test(f),
    "/remote/key": lambda s, f: act_remote_key(f), "/remote/tv": lambda s, f: act_remote_tv(f, s["user"]),
    "/update": lambda s, f: act_update(f), "/os-update": lambda s, f: act_os_update_now(),
    "/api-token": lambda s, f: act_api_token(), "/restart": lambda s, f: _restart(s),
    "/reboot": lambda s, f: _reboot(s), "/tls": lambda s, f: act_tls(f), "/tls/self": lambda s, f: act_tls_self(),
    "/recording": lambda s, f: act_recording(f), "/recording/eject": lambda s, f: act_eject(),
    "/cec-remote": lambda s, f: act_cec_remote(f), "/cec-learn": lambda s, f: act_cec_learn(f),
    "/mixer": lambda s, f: act_mixer(f),
    "/mixer/set": lambda s, f: act_mixer_set(f),
    "/output/source": lambda s, f: act_output_source(f, s["user"]),
}


def op_action(token="", csrf="", path="", form=None):
    """A change from the web interface: only for a valid session with its CSRF token (checked here, not by
    the front end)."""
    s = SESSIONS.get(token)
    if not s or not isinstance(csrf, str) or not secrets.compare_digest(csrf.encode(), s["csrf"].encode()):
        return {"login": True}
    if path == "/logout":
        SESSIONS.drop(token)
        return {"logout": True}
    fn = ACTIONS.get(path)
    if not fn:
        return {"code": 404}
    form = {str(k): str(v) for k, v in (form or {}).items()} if isinstance(form, dict) else {}
    try:
        r = fn(s, form)
    except GuardError as e:  # a change that did not read back from the card as written
        r = ("err", str(e))
    if isinstance(r, dict):
        return r
    s["flash"] = r
    return {"redirect": "/update" if path == "/update" and r[0] == "ok" else "/"}


def op_api_auth(token="", ip=""):
    if token_ok(token):
        return True
    api_failure(ip)
    return False


def op_api_post(token="", ip="", path="", data=None):
    if not token_ok(token):
        api_failure(ip)
        return [401, {"error": "missing or wrong API token"}]
    if path == "/api/v1/session":
        return op_api_session(ip)
    try:
        return list(api_post(str(path), data if isinstance(data, dict) else {}))
    except GuardError as e:  # a change that did not read back from the card as written
        return [500, {"ok": False, "error": str(e)}]


def op_api_session(ip):
    """POST /api/v1/session: a web interface session for the holder of the API token, as an administrator. The
    endpoint manager opens the device's pages through itself with it, so nobody signs in to each device. (The
    token already allows as much: updates, reboots, every setting.)"""
    user = admin_user()
    if not user:
        return [500, {"error": "no administrator account on the device"}]
    log("api: web session for %s (endpoint manager) from %s" % (user, ip))
    return [200, {"session": SESSIONS.create(user), "user": user}]


def op_http_token(token="", ip=""):
    """A token sent over plain HTTP went over the network unencrypted: if it is the valid one, it is replaced."""
    if not token_ok(token):
        return False
    try:
        os.remove(API_TOKEN_FILE)
    except OSError:
        pass
    api_token()
    write_atomic(API_TOKEN_NOTE, "Replaced on %s: the previous token was sent over plain HTTP (not HTTPS) "
                                 "from %s.\n" % (time.strftime("%Y-%m-%d %H:%M"), ip), 0o600)
    log("api: the token was sent over plain HTTP from %s: replaced with a new one" % ip)
    return True


BROKER_OPS = {"login": op_login, "session": op_session, "logout": op_logout, "action": op_action,
              "api_auth": op_api_auth, "api_post": op_api_post, "api_login": op_api_login,
              "http_token": op_http_token}
