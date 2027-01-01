"""The mixer's control page and its settings card."""
import json

from .hostname import ndi_host_name
from .mixer import (mixer_config, MIXER_DECK_ACTIONS, MIXER_FADES, MIXER_KEY_ACTIONS, mixer_keypads, MIXER_NDI,
                    MIXER_PREVIEW_FPS, MIXER_PROGRAM_FPS, MIXER_ROLES, mixer_state, MIXER_THUMB_FPS)
from .pages import page
from .util import esc


def keypads_html():
    """The function of every key, for each keypad plugged in or set up before, laid out like the keypad."""
    html = ""
    for pad in mixer_keypads():
        if not pad["plugged"] and not pad["custom"]:
            continue
        html += ('<p class="status">%s%s</p><div class="mix-deck" style="grid-template-columns:repeat(%d,minmax(96px,1fr))">'
                 '%s</div><label class="check"><input type="checkbox" name="deck_%s_default" value="1"> Back to the '
                 'default layout</label>' % (
                     esc(pad["name"]), "" if pad["plugged"] else " (not plugged in)", pad["cols"], "".join(
                         '<select name="deck_%s_%d" aria-label="Row %d, key %d">%s</select>' % (
                             pad["id"], i, i // pad["cols"] + 1, i % pad["cols"] + 1, "".join(
                                 '<option value="%s"%s>%s</option>' % (a, " selected" if a == key else "", name)
                                 for a, name in MIXER_DECK_ACTIONS)) for i, key in enumerate(pad["keys"])), pad["id"]))
    if not html:
        return ('<p class="hint">Plug in a supported keypad with screens in its keys while mixer mode is on, then '
                'reload this page to change what its keys do.</p>')
    return html + ('<p class="hint">As seen from the front; a source&#39;s key puts it on preview. Each model keeps its own layout; one that has not been '
                   'set up starts with the default. The key of a source that is not set up stays dark.</p>')


def mixer_settings_html(hidden, outs, srcs):
    """The dashboard's Mixer tab: mixer mode on or off, the sources, the overlay and each output's role."""
    cfg = mixer_config()
    roles = dict(cfg["roles"])
    if not any(roles.values()):  # a first set-up: program on the first output, multiview on the second
        for o, role in zip(outs, ("program", "multiview")):
            roles[o["n"]] = role
    rows = "".join(
        '<tr><td class="mix-k">%d</td><td><input type="text" name="src%d" value="%s" placeholder="Stream name" '
        'maxlength="159" list="mix-src" aria-label="Source %d stream name"></td><td><input type="text" '
        'name="src%d_ip" value="%s" placeholder="Any host" maxlength="15" aria-label="Source %d IP"></td><td>'
        '<input type="text" name="src%d_label" value="%s" placeholder="Label" maxlength="40" '
        'aria-label="Source %d label"></td></tr>' % (
            s["k"], s["k"], esc(s["stream"]), s["k"], s["k"], esc(s["ip"]), s["k"], s["k"], esc(s["label"]),
            s["k"]) for s in cfg["sources"])
    role_fields = "".join(
        '<div><label>Output %d &middot; %s</label><select name="role%d">%s</select></div>' % (
            o["n"], esc(o["connector"]), o["n"], "".join(
                '<option value="%s"%s>%s</option>' % (v, " selected" if roles.get(o["n"], "") == v else "", t)
                for v, t in MIXER_ROLES)) for o in outs) or '<p class="hint">No display outputs reported.</p>'
    st = mixer_state(cfg)
    status = ('<p class="status">On: program <b>%s</b>, preview <b>%s</b>, overlay %s. '
              '<a class="button" href="mixer">Open the mixer</a> '
              '<a class="button secondary" href="remote/mixer">Phone console</a></p>' % (
                  esc(next((s["label"] for s in st["sources"] if s["source"] == st["program"]), "-")),
                  esc(next((s["label"] for s in st["sources"] if s["source"] == st["preview"]), "-")),
                  "on" if st["overlay"] else "off") if st["on"] else
              '<p class="hint">Mixer mode is off: every output plays its own stream.</p>')
    return (
        '<section class="card" id="mixer" data-pane="mixer"><h2>Mixer <span class="badge%s">%s</span></h2>%s'
        '<form method="post" action="mixer">%s'
        '<label class="check"><input type="checkbox" name="on" value="1"%s> Mixer mode '
        '<span class="hint">(switch between the sources below; the outputs show the program, preview or '
        'multiview)</span></label>'
        '<h3 class="group">Sources</h3><table class="mix-srcs"><tbody>%s</tbody></table>'
        '<datalist id="mix-src">%s</datalist>'
        '<p class="hint">Empty IP = any host. The label is what the mixer and the multiview show (else the stream '
        'name). NDI streams only.</p>'
        '<h3 class="group">Overlay</h3><div class="row"><div><label>Overlay stream (optional)</label>'
        '<input type="text" name="overlay" value="%s" placeholder="None" maxlength="159" list="mix-src"></div>'
        '<div><label>Overlay source IP</label><input type="text" name="overlay_ip" value="%s" placeholder="Any" '
        'maxlength="15"></div></div><p class="hint">Shown over the program when switched on in the mixer: a '
        'stream with an alpha channel, like an output&#39;s own overlay.</p>'
        '<h3 class="group">Crossfade</h3><div class="row"><div><label>AUTO crossfade length</label>'
        '<select name="fade_ms">%s</select></div></div>'
        '<h3 class="group">Frame rates</h3><div class="row"><div><label>Preview (pictures a second)</label>'
        '<select name="preview_fps">%s</select></div><div><label>Multiview small views</label>'
        '<select name="thumb_fps">%s</select></div><div><label>Program (screens and NDI PROGRAM)</label>'
        '<select name="program_fps">%s</select></div></div><p class="hint">Fewer pictures a second take less of '
        'the CPU. Program at 30: a 60p source goes out as 1080p30 and costs half; the sound is unchanged.</p>'
        '<h3 class="group">Keyboard</h3><label class="check"><input type="checkbox" name="keyboard" value="1"%s> '
        'A keyboard plugged into the device runs the mixer</label><div class="mix-keys">%s</div>'
        '<p class="hint">Click a field and press its key; Backspace or Delete leaves it without one. The lock key '
        'switches the keyboard and the keypad off until it is pressed again (the multiview shows it). While the mixer '
        'runs, the keyboard types nowhere else. The mixer page uses these keys too.</p>'
        '<h3 class="group">Keypad</h3>%s'
        '<h3 class="group">Outputs</h3><div class="row">%s</div>'
        '<h3 class="group">NDI outputs</h3>%s'
        '<p class="hint">Sent on the network as &ldquo;%s (PROGRAM)&rdquo; and so on, for a recorder, a stream or '
        'another screen: program with the overlay and the sound, preview, multiview. Each is compressed only '
        'while something receives it.</p>'
        '<details class="more"><summary>More info</summary><p class="hint">Program is what goes on air; preview '
        'is the source a cut puts on air next; the multiview shows every source in a grid (from their '
        'low-bandwidth streams), the program framed in red and the preview in green. An output with a mixer role '
        'ignores its own stream settings; one without plays its own stream as usual. A cut is instant: program and '
        'preview are both received in full all the time. Saving switches on the outputs given a role, and '
        'restarts the player.</p></details>'
        '<button>Save mixer</button></form></section>' % (
            " on" if st["on"] else "", "on" if st["on"] else "off", status, hidden, " checked" if cfg["on"] else "",
            rows, "".join('<option value="%s">%s</option>' % (esc(x["stream"]), esc(x["name"])) for x in srcs),
            esc(cfg["overlay"]), esc(cfg["overlay_ip"]), "".join(
                '<option value="%d"%s>%s s</option>' % (v, " selected" if v == cfg["fade_ms"] else "",
                                                       ("%.2f" % (v / 1000)).rstrip("0").rstrip("."))
                for v in MIXER_FADES), "".join(
                '<option value="%d"%s>%s</option>' % (v, " selected" if v == cfg["preview_fps"] else "", t)
                for v, t in MIXER_PREVIEW_FPS), "".join(
                '<option value="%d"%s>%s</option>' % (v, " selected" if v == cfg["thumb_fps"] else "", t)
                for v, t in MIXER_THUMB_FPS), "".join(
                '<option value="%d"%s>%s</option>' % (v, " selected" if v == cfg["program_fps"] else "", t)
                for v, t in MIXER_PROGRAM_FPS), " checked" if cfg["keyboard"] else "", "".join(
                '<div><label>%s</label><input type="text" name="key_%s" value="%s" placeholder="No key" maxlength="16" '
                'autocomplete="off" data-key></div>' % (name, action, cfg["keys"][action].capitalize())
                for action, name, _ in MIXER_KEY_ACTIONS), keypads_html(), role_fields, "".join(
                '<label class="check"><input type="checkbox" name="ndi_%s" value="1"%s> %s%s</label>' % (
                    k, " checked" if cfg["ndi"][k] else "", name,
                    "" if not st["on"] or st["ndi"].get(k) is None else
                    ' <span class="hint">(%d receiving)</span>' % st["ndi"][k]) for k, name in MIXER_NDI),
            esc(ndi_host_name())))


def mixer_page(session):
    """The control page: program and preview buses, cut, overlay. Its script (static/mixer.js) keeps it up to date."""
    cfg = mixer_config()
    st, keys = mixer_state(cfg), cfg["keys"]
    if not st["on"]:
        body = ('<section class="card"><h2>Mixer</h2><p>Mixer mode is off, or has no sources or outputs set up.</p>'
                '<a class="button" href="./#mixer">Set up the mixer</a></section>')
        return page("Mixer", body, session["user"], session["csrf"])

    def bus(name):
        return "".join(
            '<button type="button" class="mix-src" data-bus="%s" data-src="%d" title="%s"><span class="mix-n">%d'
            '</span><span class="mix-label">%s</span><span class="mix-state" data-state="%d">%s</span></button>' % (
                name, s["source"], esc(s["stream"]), s["source"], esc(s["label"]), s["source"], esc(s["state"]))
            for s in st["sources"])
    body = (
        '<div id="mixer" data-csrf="%s" data-keys="%s"><div class="mix-top"><h2>Mixer</h2><span class="mix-msg" id="mix-msg" '
        'role="status"></span><span class="mix-behind" id="mix-behind" hidden>The Pi is behind: preview and '
        'multiview slowed down</span><a href="remote/mixer" class="mix-setup">Phone console</a>'
        '<a href="./#mixer" class="mix-setup">Set up</a></div>'
        '<div class="mix-bus"><h3>Program</h3><div class="mix-row" data-row="program">%s</div></div>'
        '<div class="mix-bus"><h3>Preview</h3><div class="mix-row" data-row="preview">%s</div></div>'
        '<div class="mix-actions"><button type="button" class="mix-cut" id="mix-cut">CUT</button>'
        '<button type="button" class="mix-auto" id="mix-auto">AUTO</button>'
        '<button type="button" class="mix-ovl" id="mix-ovl"%s>Overlay</button>'
        '<button type="button" class="mix-blank" id="mix-blank">BLANK</button>'
        '<button type="button" class="mix-freeze" id="mix-freeze">FREEZE</button></div>'
        '<p class="hint">Keys: %s. A source&#39;s key puts it on preview, with Shift on program. Blank: program '
        'black and silent; freeze: its picture held, the sound on.%s</p>'
        '</div>' % (session["csrf"], esc(json.dumps({k: a for a, k in keys.items() if k and a != "lock"})), bus("program"),
                    bus("preview"),
                    "" if st["overlay_stream"] else " disabled title=\"No overlay stream set up\"",
                    esc(", ".join("%s %s" % (keys[a].capitalize(), name.lower()) for a, name, _ in MIXER_KEY_ACTIONS
                                  if keys[a] and a != "lock" and (not a.startswith("src") or a == "src1"))),
                    "" if st["player"] else ' <span class="warn">The player is not running.</span>'))
    return page("Mixer", body, session["user"], session["csrf"], script="mixer.js", wide=True)
