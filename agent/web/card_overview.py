"""The Overview tab: the Device card and what each output shows and each input sends."""
from .clock import clock_text
from .health import health, ndi_info, version
from .hostname import device_name, ndi_host_name
from .output_settings import default_in_stream
from .recording import recording
from .schedule import os_update_text
from .traffic import TRAFFIC
from .util import esc, MODEL, SERIAL
from .widgets import more
from .wifi import wifi_enabled, wifi_state_text


def device_card(net, outs, ins):
    """Address, traffic, health and software, with more details folded away."""
    hl, hw = health()
    ndi = ndi_info()
    ndi_text = "SDK %s &middot; Full NDI (SpeedHQ) receive and send" % esc(ndi["version"] or "?")
    if ndi["hx_receive"]:
        ndi_text += " &middot; NDI|HX receive available"
    else:
        ndi_text += ('<span class="hint block">NDI|HX: not available &ndash; the standard NDI SDK has no HX '
                     'decoder or encoder (that needs the NDI Advanced SDK and a vendor licence from NDI). '
                     'Software HX senders automatically send Full NDI to this device instead; cameras that '
                     'only send HX will not show a picture.</span>')
    rows = [
        ("IP address", '<span data-k="ip">%s</span>' % esc(net["address"] or "-")),
        ("Network traffic", '<span data-k="net">%s</span>' % esc(TRAFFIC.text()) + more(
            'Everything this device receives and sends on the network (wired and Wi-Fi). A Full NDI 1080p60 stream '
            'takes up to about 130 Mbit/s, depending on the picture (still images far less).')),
        ("Health", '<span data-k="health">%s</span>' % esc(hl)),
        ("Power / cooling", '<span data-k="power" class="%s">%s</span>' % ("" if hw == "OK" else "warn", esc(hw))),
        ("Software", "PiNDI %s" % esc(version())),
    ]
    details = ([("Wi-Fi", wifi_state_text())] if wifi_enabled() else []) + [
        ("NDI", ndi_text),
        ("Device name", "%s <span class=\"hint\">(NDI sources from this device: %s (&hellip;))</span>" %
         (esc(device_name()), esc(ndi_host_name()))),
        ("Serial", esc(SERIAL)),
        ("Model", esc(MODEL)),
        ("OS updates", os_update_text()),
        ("Clock", clock_text()),
        ("Outputs", "%d display output%s" % (len(outs), "" if len(outs) == 1 else "s")),
        ("Inputs", "%d capture device%s" % (len(ins), "" if len(ins) == 1 else "s")),
    ]
    return ('<section class="card" data-pane="overview"><h2>Device</h2><dl>%s</dl>'
                 '<details class="cfg" id="device-more"><summary>More details</summary><dl>%s</dl></details>'
                 '</section>' % ("".join("<dt>%s</dt><dd>%s</dd>" % r for r in rows),
                                 "".join("<dt>%s</dt><dd>%s</dd>" % r for r in details)))


def glance_card(outs, ins):
    """At a glance: what each output shows and each input sends (their cards are on their own tabs)."""
    glance = ['<tr><td>Output %d &middot; %s</td><td data-k="out%d.source">%s</td><td><span data-k="out%d.state" '
              'class="state%s">%s</span></td></tr>' %
              (o["n"], esc(o["connector"]), o["n"], esc(o["source"] or "-"), o["n"],
               " playing" if o["state"].startswith("playing") else "", esc(o["state"]))
              if o["enabled"] else '<tr><td>Output %d &middot; %s</td><td>-</td><td>disabled</td></tr>' %
              (o["n"], esc(o["connector"])) for o in outs]
    glance += ['<tr><td>%s</td><td>%s</td><td><span data-k="in%d.state" class="state%s">%s</span></td></tr>' %
               (esc(i["label"]), esc(i["name"] or default_in_stream(i["slot"])) if i["slot"] else "-", i["slot"] or 0,
                " onair" if "ON AIR" in i["state"] else " playing" if i["state"].startswith("sending") else "",
                esc(i["state"] or ("starting" if i["enabled"] else "off")))
               for i in ins]
    rec = recording()
    if rec["encoder"] and (rec["drive"] or rec["inputs"]):
        glance.append('<tr><td>Recording</td><td data-k="rec.drive">%s</td><td><span data-k="rec.state" '
                      'class="state">%s</span></td></tr>' % (esc(rec["drive_text"]), esc(rec["state"])))
    if glance:
        return ('<section class="card" data-pane="overview"><h2>Outputs and inputs</h2><table>%s</table>'
                     '</section>' % "".join(glance))
    return ""
