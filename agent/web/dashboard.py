"""The dashboard: the device's status and every settings card, on tabs."""
from .card_input import input_cards
from .card_network import network_card, wifi_card
from .card_outgoing import outgoing_card
from .card_output import output_cards, sources_card
from .card_overview import alerts, device_card, screens_card, sending_card
from .card_recording import recording_card
from .card_settings import device_settings_card, password_card
from .card_system import api_card, system_card
from .encoders import h264_encoder, hx_send_available, srt_available
from .input_stream_fields import Sending
from .inputs import inputs
from .mixer_page import mixer_settings_html
from .network import live_network
from .outputs import outputs
from .overlay import visible_sources
from .pages import page
from .util import esc
from .widgets import csrf_field


TABS = [("overview", "Overview"), ("outputs", "Screens"), ("inputs", "Inputs"), ("mixer", "Mixer"),
        ("network", "Network"), ("system", "System")]
ICONS = {  # line icons (24x24, drawn with the text colour) for the phone's tab bar
    "overview": '<rect x="3" y="3" width="7" height="7" rx="1.5"/><rect x="14" y="3" width="7" height="7" rx="1.5"/>'
                '<rect x="3" y="14" width="7" height="7" rx="1.5"/><rect x="14" y="14" width="7" height="7" rx="1.5"/>',
    "outputs": '<rect x="2" y="4" width="20" height="13" rx="2"/><path d="M8 21h8M12 17v4"/>',
    "inputs": '<rect x="2" y="6" width="14" height="12" rx="2"/><path d="M16 10l6-3v10l-6-3"/>',
    "mixer": '<path d="M5 21v-7M5 10V3M12 21v-9M12 8V3M19 21v-5M19 12V3M2 14h6M9 8h6M16 16h6"/>',
    "network": '<path d="M2 9a15 15 0 0 1 20 0M5 12.5a10 10 0 0 1 14 0M8.5 16a5 5 0 0 1 7 0"/>'
               '<circle cx="12" cy="19.5" r="1"/>',
    "system": '<circle cx="12" cy="12" r="3"/><path d="M12 2v3M12 19v3M2 12h3M19 12h3M4.9 4.9 7 7M17 17l2.1 2.1'
              'M4.9 19.1 7 17M17 7l2.1-2.1"/>',
}


def dashboard(session):
    csrf = session["csrf"]
    hidden = csrf_field(csrf)
    parts = []

    flash = session.pop("flash", None)
    session["flash"] = None
    if flash:
        parts.append('<div class="msg %s">%s</div>' % (flash[0], esc(flash[1])))

    if session.get("net") is not None:  # the broker's pending network change
        parts.append(
            '<div class="msg warn"><b>New network settings are active.</b> They will be undone in '
            '<span id="countdown">%d</span> s unless you keep them.<form method="post" action="network/confirm">'
            '%s<button>Keep these settings</button> <button class="secondary" formaction="network/revert">'
            'Undo now</button></form></div>' % (session["net"], hidden))

    net = live_network()
    outs = outputs()
    ins = inputs()

    # Tabs: each card says which one it is on (data-pane); without JavaScript they are all shown.
    parts.append('<nav class="tabs">%s</nav>' % "".join(
        '<a href="#%s" data-tab="%s"><svg viewBox="0 0 24 24" aria-hidden="true">%s</svg><span>%s</span></a>' %
        (t, t, ICONS[t], label) for t, label in TABS))

    parts.append(alerts())
    parts.append(screens_card(outs, hidden))
    parts.append(sending_card(ins))
    parts.append(device_card(net, outs, ins))

    parts.extend(output_cards(outs, hidden))
    srcs = visible_sources()
    parts.append(sources_card(outs, srcs))

    sending = Sending(hx_send_available(), h264_encoder(), srt_available(), net["address"])
    cards = input_cards(ins, hidden, sending)
    parts.append(outgoing_card(hidden))
    parts.extend(cards)
    parts.append(recording_card(hidden))

    parts.append(mixer_settings_html(hidden, outs, srcs))

    parts.append(network_card(hidden, net))
    parts.append(wifi_card(hidden, session["secrets"]))

    parts.append(system_card(hidden))
    parts.append(device_settings_card(hidden))
    parts.append(password_card(hidden, session["user"]))
    parts.append(api_card(hidden, session["secrets"]))  # API and certificate: folded, last

    return page("PiNDI", "".join(parts), session["user"], csrf)
