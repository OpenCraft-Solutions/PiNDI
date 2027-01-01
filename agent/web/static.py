"""The style sheet, scripts and icon, served as they are (from static/)."""
import os

_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")


def _read(name):
    with open(os.path.join(_DIR, name), encoding="utf-8", newline="") as f:
        return f.read()


CSS = _read("style.css")
JS = _read("app.js")  # every page's script
# The mixer's control page's script. A click or key posts the change to /mixer/set and shows the state that comes
# back; the state is also fetched every second, so the page follows changes made elsewhere (another browser, the API).
MIXER_JS = _read("mixer.js")
# The remote control page (/remote/<n>): its own look and script, full screen on a phone.
REMOTE_CSS = _read("remote.css")
REMOTE_JS = _read("remote.js")
MIXER_REMOTE_CSS = _read("mixer-remote.css")
MIXER_REMOTE_JS = _read("mixer-remote.js")
FAVICON = _read("favicon.svg")
