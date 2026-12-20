"""The dashboard: the device's status and every settings card, on tabs."""
from .card_input import input_cards
from .card_network import network_card, wifi_card
from .card_outgoing import outgoing_card
from .card_output import output_cards, sources_card
from .card_overview import device_card, glance_card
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
            '<span id="countdown">%d</span> s unless you keep them.<form method="post" action="/network/confirm">'
            '%s<button>Keep these settings</button> <button class="secondary" formaction="/network/revert">'
            'Undo now</button></form></div>' % (session["net"], hidden))

    net = live_network()
    outs = outputs()
    ins = inputs()

    # Tabs: each card says which one it is on (data-pane); without JavaScript they are all shown.
    tabs = [("overview", "Overview"), ("outputs", "Outputs"), ("inputs", "Inputs"), ("mixer", "Mixer"),
            ("settings", "Settings"), ("system", "System")]
    parts.append('<nav class="tabs">%s</nav>' % "".join(
        '<a href="#%s" data-tab="%s">%s</a>' % (t, t, label) for t, label in tabs))

    parts.append(device_card(net, outs, ins))
    parts.append(glance_card(outs, ins))
    parts.extend(output_cards(outs, hidden))
    srcs = visible_sources()
    parts.append(sources_card(outs, srcs))
    parts.append(mixer_settings_html(hidden, outs, srcs))

    # Outgoing streams (capture devices)
    sending = Sending(hx_send_available(), h264_encoder(), srt_available(), live_network()["address"])
    cards = input_cards(ins, hidden, sending)
    parts.append(outgoing_card(hidden))
    parts.extend(cards)
    parts.append(recording_card(hidden))

    parts.append(device_settings_card(hidden))
    api = api_card(hidden, session["secrets"])  # shown last, on the System tab
    parts.append(network_card(hidden, net))
    parts.append(wifi_card(hidden, session["secrets"]))
    parts.append(password_card(hidden, session["user"]))
    parts.append(system_card(hidden))
    parts.append(api)

    return page("PiNDI", "".join(parts), session["user"], csrf)
