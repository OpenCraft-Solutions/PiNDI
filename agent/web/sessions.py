"""Signed-in sessions and CSRF tokens."""
import secrets
import threading
import time

from .config import SESSION_TTL


class Sessions:
    def __init__(self):
        self.lock = threading.Lock()
        self.items = {}

    def create(self, user):
        token = secrets.token_urlsafe(32)
        with self.lock:
            now = time.time()
            for t in [t for t, s in self.items.items() if s["expires"] <= now]:
                del self.items[t]
            self.items[token] = {"user": user, "csrf": secrets.token_urlsafe(24),
                                 "expires": time.time() + SESSION_TTL, "flash": None}
        return token

    def get(self, token):
        with self.lock:
            s = self.items.get(token or "")
            if s and s["expires"] > time.time():
                s["expires"] = time.time() + SESSION_TTL
                return s
            self.items.pop(token or "", None)
            return None

    def drop(self, token):
        with self.lock:
            self.items.pop(token or "", None)

    def drop_user(self, user, keep=None):
        """Sign user out everywhere except the session keep (after a password change)."""
        with self.lock:
            for t in [t for t, s in self.items.items() if s["user"] == user and s is not keep]:
                del self.items[t]


SESSIONS = Sessions()
