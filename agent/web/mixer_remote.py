"""The mixer's console for a phone or tablet (/remote/mixer): full screen, as many and as large buttons as fit. The
page brings the state; its script (static/mixer-remote.js) makes the buttons, lays them out and keeps them up to date,
with the mixer page's own requests (mixer/set, mixer/state)."""
import json

from .hostname import device_name
from .mixer import mixer_state
from .pages import prefix
from .remote_page import app_head, app_manifest
from .util import esc


def mixer_remote_page(session):
    name = device_name()
    return app_head("Mixer · %s" % name, "Mixer" if name.lower() == "pindi" else name[:14], "mixer",
                    "mixer-remote.css") + (
        '<body class="mc"><main id="mc" data-csrf="%s" data-state="%s">'
        '<div class="mc-top"><a class="mc-icon" href="./#mixer" aria-label="Back to the device">&#8249;</a>'
        '<div class="mc-title"><b>%s &middot; Mixer</b><span id="mc-msg" role="status"></span></div>'
        '<div class="mc-tap" id="mc-tap" role="group" aria-label="A source goes to">'
        '<button type="button" data-tap="preview" aria-pressed="true">PVW</button>'
        '<button type="button" data-tap="program" aria-pressed="false">PGM</button></div>'
        '<button type="button" class="mc-icon" id="mc-full" aria-label="Full screen">&#x26F6;</button></div>'
        '<div class="mc-desk" id="mc-desk"><div class="mc-banks" id="mc-banks"></div>'
        '<div class="mc-fns" id="mc-fns"></div></div>'
        '<div class="mc-off" id="mc-off" hidden><p>Mixer mode is off, or has no sources or outputs set up.</p>'
        '<a href="./#mixer">Set up the mixer</a></div>'
        '</main><script src=mixer-remote.js></script></body></html>') % (
            esc(session["csrf"]), esc(json.dumps(mixer_state())), esc(name))


def mixer_remote_manifest():
    """Added to a phone's home screen, the console opens full screen, either way up."""
    name = device_name()
    plain = name.lower() == "pindi"
    return app_manifest("PiNDI mixer" if plain else "PiNDI mixer %s" % name, "Mixer" if plain else name[:12],
                        "%s/remote/mixer" % prefix(), "any")
