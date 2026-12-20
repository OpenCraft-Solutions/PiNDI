"""The Inputs tab's first card: outgoing streams, and setting up HDMI bridges on the camera connectors."""
from .csi import camera_connectors, csi_audio, csi_audio_status, CSI_LANES, csi_status
from .env import read_env
from .hostname import ndi_host_name
from .tally import tally_html
from .util import esc
from .widgets import more, options


def outgoing_card(hidden):
    """What is sent and under which name, with the camera connectors' setup folded away."""
    return ('<section class="card" id="outgoing" data-pane="inputs"><h2>Outgoing streams</h2>'
            '<p class="hint">Nothing is sent until you enable it on its input. An NDI stream appears on the '
            'network as "%s (name)".</p>%s%s</section>' % (
                esc(ndi_host_name()), tally_html(read_env(), hidden), connectors_html(hidden)))


def connectors_html(hidden):
    """Camera connectors: HDMI-to-CSI-2 bridges (set up in config.txt, so at the next boot)."""
    conns = camera_connectors()
    if not conns:
        return ""
    env = read_env()
    selects, restart = [], False
    for key, label, lanes in conns:
        want = env.get("PINDI_CSI_" + key, "")
        note, pending = csi_status(key, want)
        restart |= pending
        selects.append('<div><label>%s</label><select name="%s">%s</select>%s</div>' % (
            esc(label), key.lower(), options([c for c in CSI_LANES if not c[0] or c[0] in lanes], want),
            '<span class="hint block%s">%s</span>' % (" warn" if pending else "", esc(note)) if note else ""))
    want = csi_audio(env)
    note, pending = csi_audio_status(want)
    restart |= pending
    selects.append(
        '<div><label>HDMI audio (I2S)</label><select name="audio">%s</select>%s%s</div>' % (
            options([("", "Off")] + [(key, "From the bridge on %s" % label) for key, label, _ in conns], want),
            '<span class="hint block%s">%s</span>' % (" warn" if pending else "", esc(note)) if note else "",
            more('Wire the bridge&#39;s audio header to the Pi: SCK/BCK to GPIO 18 (pin 12), WS/LRCK to GPIO 19 '
                 '(pin 35), SD/DATA to GPIO 20 (pin 38), GND to GND. One bridge only: the Pi has one set of I2S '
                 'pins.')))
    connectors = (
        '<details class="cfg" id="csi"%s><summary>Camera connectors%s</summary><p class="hint">An '
        'HDMI-to-CSI-2 bridge (Toshiba TC358743 boards, e.g. C779 or C790) on a camera connector works as an '
        'input like a USB capture card, once it is set up here and the device has restarted.</p>%s'
        '<form method="post" action="/csi">%s<div class="row">%s</div>'
        '<button>Save</button></form>%s</details>' % (
            " open" if restart else "", " &middot; restart needed" if restart else "",
            more('4 lanes need a board and ribbon cable with all four.'), hidden, "".join(selects),
            '<form method="post" action="/reboot" data-confirm="Reboot the device now?">%s<button '
            'class="secondary">Reboot now</button></form>' % hidden if restart else ""))
    return connectors
