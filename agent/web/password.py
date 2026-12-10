"""Changing the login password."""
import time

from .pam import check_password
from .sessions import SESSIONS
from .util import log, run


def act_password(session, form):
    current, new, confirm = form.get("current", ""), form.get("new", ""), form.get("confirm", "")
    if not check_password(session["user"], current):
        time.sleep(1)
        return ("err", "Current password is wrong.")
    if new != confirm:
        return ("err", "The new passwords do not match.")
    if not new:
        return ("err", "The new password cannot be empty.")
    if any(c in new for c in ":\r\n\0"):
        return ("err", "The password cannot contain ':' or line breaks.")
    r = run("chpasswd", input="%s:%s\n" % (session["user"], new))
    if r.returncode:
        return ("err", "Could not change the password: %s" % r.stderr.strip())
    SESSIONS.drop_user(session["user"], keep=session)
    log("password changed for %s" % session["user"])
    return ("ok", "Password changed. Other sign-ins of %s were signed out." % session["user"])
