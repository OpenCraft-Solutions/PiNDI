"""The Inputs tab's input cards: each capture device's status and what it sends."""
import re

from .input_capture_fields import capture_fields
from .input_stream_fields import watch_line
from .output_settings import default_in_stream
from .remote_source import remote_fields, remote_panel
from .tally import tally_fields
from .util import esc


def input_cards(ins, hidden, sending):
    """One card per input (detected, or configured and unplugged), or a note that there is none."""
    used = {i["slot"] for i in ins if i["slot"]}
    free_slots = [n for n in range(1, 9) if n not in used]
    cards = []
    for i in ins:
        slot = i["slot"] or (free_slots.pop(0) if free_slots else 0)
        cards.append(input_card(i, slot, hidden, sending))
    if not cards:
        cards.append('<section class="card" data-pane="inputs"><h2>Inputs</h2><p class="hint">No capture devices '
                     'detected. Plug in a USB HDMI capture card and reload this page.</p></section>')
    return cards


def input_card(i, slot, hidden, sending):
    """An input's card: its status and preview, and its settings folded away."""
    cap_choices = [("", "Automatic (best up to 1080p30)")] + i["modes"]
    if i["mode"] and i["mode"] not in dict(i["modes"]):
        cap_choices.append((i["mode"], i["mode"]))
    state = i["state"] or ("starting" if i["enabled"] else "off")
    live = ""
    if i["enabled"] and i["live_mode"] and state.startswith("ready"):
        live = " &middot; %s &middot; camera delivers %s fps" % (esc(i["live_mode"]), esc(i["cam_fps"] or "0"))
    elif i["enabled"] and i["live_mode"]:
        live = " &middot; %s &middot; %s fps sent" % (esc(i["live_mode"]), esc(i["fps"]))
        if i["cam_fps"]:
            live += " (camera delivers %s fps" % esc(i["cam_fps"])
            if i["damaged"] not in ("", "0"):
                live += ", %s damaged frame%s skipped in the last 2 s" % (
                    esc(i["damaged"]), "" if i["damaged"] == "1" else "s")
            live += ")"
    if i["audio"]:
        live += " &middot; audio: %s" % esc(i["audio"])
    if i["picture"]:
        live += " &middot; %s" % esc(i["picture"])
    if i["tally_problem"]:
        live += ' &middot; <span class="warn">tally: %s</span>' % esc(i["tally_problem"])
    k = "in%d." % slot
    remove = ('<button class="secondary" name="remove" value="1">Forget this device</button>'
              if not i["present"] else "")
    fields = capture_fields(i, sending, cap_choices)
    preview = ""
    if i["slot"] and i["enabled"] and i["present"]:  # made by the sender, which runs the enabled inputs only
        preview = ('<div class="preview" id="pv-in%d" hidden><img class="thumb none" data-thumb="in%d" '
                   'alt="What input %d captures now"></div>' % (slot, slot, slot))
    return (
        '<section class="card" data-pane="inputs">%s<h2>%s <span class="badge%s">%s</span></h2>'
        '<p class="status">Status: <span data-k="%sstate" class="state%s">%s</span>%s</p>%s%s%s'
        '<details class="cfg" id="in-%s"><summary>Settings</summary>'
        '<p class="hint">Device: <code>%s</code></p>'
        '<form method="post" action="outgoing">%s<input type="hidden" name="device" value="%s">'
        '<input type="hidden" name="slot" value="%d">'
        '<label class="check"><input type="checkbox" name="enabled" value="1"%s> Send this input</label>'
        '<div class="row"><div><label>Stream name</label><input type="text" name="name" value="%s" '
        'placeholder="%s" maxlength="100"></div>%s</div>%s'
        '<button>Save</button> %s</form></details></section>' %
        (preview, esc(i["label"]), " on" if i["present"] else "", "connected" if i["present"] else "not connected",
         k, " onair" if "ON AIR" in state else " playing" if state.startswith("sending") else "",
         esc(state), live, watch_line(i, sending), remote_panel(i, slot, hidden),
         '<label class="check"><input type="checkbox" data-preview="in%d"> Preview <span class="hint">(a still '
         'every 2 s while this page is open)</span></label>' % slot if preview else "",
         esc(re.sub(r"\W+", "-", i["id"]).strip("-")), esc(i["id"]), hidden,
         esc(i["id"]), slot, " checked" if i["enabled"] else "", esc(i["name"]), esc(default_in_stream(slot)),
         fields, tally_fields(i) + remote_fields(i), remove))
