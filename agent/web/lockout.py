"""Sign-in attempts: delays and lockouts after wrong passwords, per user and per address."""
import threading
import time

from .util import log


WELL_KNOWN_PASSWORDS = {"pindi", "raspberry", "password", "admin", "1234", "12345678", "pi"}


class Lockout:
    """After limit failures for one key within 10 minutes, that key must wait 10 minutes."""
    WINDOW, PENALTY = 600, 600

    def __init__(self, limit, what):
        self.limit, self.what = limit, what
        self.lock = threading.Lock()
        self.fails = {}  # key -> [timestamps]
        self.until = {}  # key -> locked until

    def blocked(self, key):
        with self.lock:
            return max(0, int(self.until.get(key, 0) - time.time()))

    def failure(self, key):
        now = time.time()
        with self.lock:
            for old in [a for a, t in self.until.items() if t < now]:  # forget served lockouts
                del self.until[old]
            for old in [a for a, f in self.fails.items() if now - f[-1] >= self.WINDOW]:
                del self.fails[old]
            recent = [t for t in self.fails.get(key, []) if now - t < self.WINDOW] + [now]
            self.fails[key] = recent
            if len(recent) >= self.limit:
                self.until[key] = now + self.PENALTY
                self.fails.pop(key, None)
                log("login: %s locked out for %d s after %d failures" % (self.what(key), self.PENALTY, self.limit))

    def success(self, key):
        with self.lock:
            self.fails.pop(key, None)


# Sign-ins are locked per address and user name: someone guessing (or deliberately failing) from an address
# shared with others (NAT) blocks only that name from there, not every user behind it. A wider limit per
# address stops guessing across many names. API tokens are 192-bit random values that can't be guessed, so
# wrong ones are only slowed down, never locked out: a valid token always works.
LOGIN_LOCK = Lockout(5, lambda k: "%s from %s" % (k[1], k[0]))


ADDRESS_LOCK = Lockout(30, lambda k: "every user from %s" % k)
