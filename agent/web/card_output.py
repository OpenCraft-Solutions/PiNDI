"""The Screens tab: one card per display output - what it shows, a picker to change that, its settings."""
from .cec import read_cec_remote
from .choices import (audio_choices, BANDWIDTHS, BRIGHTNESSES, MIRRORS, mode_choices, PACINGS, ROTATIONS,
                      STANDBYS, VIAS)
from .mixer import mixer_config, MIXER_ROLES
from .output_extras import cec_editor, mix_note, overlay_box, remote_box
from .output_settings import default_out_stream
from .overlay import visible_sources
from .util import esc
from .widgets import more, options


def output_cards(outs, hidden):
    """One card per display output, or a note that the player reports none."""
    any_remote = any(o["cec_remote"] and o["enabled"] for o in outs)
    shared = {"cec_cfg": read_cec_remote() if any_remote else {}, "cec_srcs": visible_sources() if any_remote else []}
    shared["ov_srcs"] = visible_sources()
    mix_cfg = mixer_config()
    shared["mix_roles"] = {n: r for n, r in mix_cfg["roles"].items() if r} if mix_cfg["on"] else {}
    shared["mix_names"] = dict(MIXER_ROLES)
    cards = []
    if not outs:
        cards.append('<section class="card" data-pane="outputs"><h2>Outputs</h2><p class="hint">No display outputs '
                     'reported - is the player running?</p></section>')
    for o in outs:
        cards.append(output_card(o, hidden, shared))
    return cards


def output_status(o):
    """What the output shows now: a preview, its state and source in a line, the rest folded away."""
    n = o["n"]
    k = "out%d." % n
    if not o["enabled"]:
        return '<p class="hint">Switched off: nothing is received and this HDMI port is off.</p>', ""
    details = ('<dt>Looking for</dt><dd data-k="%starget">%s</dd>'
               '<dt>On screen</dt><dd data-k="%sshown">%s</dd>'
               '<dt>Audio</dt><dd data-k="%saudio">%s</dd>'
               '<dt>Latency</dt><dd><span data-k="%slatency">%s</span>%s</dd>%s' %
               (k, esc(o["target"]), k, esc(o["shown"] or "-"), k, esc(o["audio"] or "-"),
                k, esc(o["latency"] or "-"),
                more('Measured per frame: from the moment the sender handed it to NDI until it was on screen. Not '
                     'included: the camera/capture before the sender and the monitor&#39;s own processing.'),
                '<dt>Overlay</dt><dd data-k="%soverlay">%s</dd>' % (k, esc(o["overlay_state"] or "-"))
                if o["overlay"] else ""))
    return (
        '<div class="preview"><img class="thumb" data-thumb="%d" alt="What output %d shows now"></div>'
        '<div class="now"><span data-k="%sstate" class="state%s">%s</span>'
        '<div class="src" data-k="%ssource">%s</div>'
        '<div class="hint"><span data-k="%svideo">%s</span> &middot; <span data-k="%sformat">%s</span></div>'
        '</div>' %
        (n, n, k, " playing" if o["state"].startswith("playing") else "", esc(o["state"]),
         k, esc(o["source"] or "-"), k, esc(o["video"] or "-"), k, esc(o["format"] or "-")),
        '<details class="cfg" id="out%d-info"><summary>Details</summary><dl>%s</dl></details>' % (n, details))


def show_picker(o, hidden, srcs):
    """Change what the output shows, live: the NDI sources on the network (and what it is set to now)."""
    if not o["enabled"] or not srcs:
        return ""
    n = o["n"]
    stream = o["stream"] or default_out_stream(n)
    ip = o["source_ip"]
    opts = []
    current = [s for s in srcs if s["stream"] == stream and (not ip or s["ip"] == ip)][:1]
    if not current:
        opts.append('<option value="%s\t%s" selected>%s%s (not found now)</option>' %
                    (esc(ip), esc(stream), esc(stream), " from " + esc(ip) if ip else ""))
    for s in srcs:
        cur = bool(current) and s is current[0]
        opts.append('<option value="%s\t%s"%s>%s</option>' % (esc(ip if cur else s["ip"]), esc(s["stream"]),
                    " selected" if cur else "", esc(s["name"])))
    return ('<form class="pick" method="post" action="output/source">%s<input type="hidden" name="n" value="%d">'
            '<label for="pick-%d">Show</label><div class="pickrow"><select id="pick-%d" name="pick">%s</select>'
            '<button>Show</button></div></form>' % (hidden, n, n, n, "".join(opts)))


def power_form(o, hidden):
    """Turn the screen off (HDMI-CEC Standby and no signal) or back on."""
    if not o["enabled"]:
        return ""
    off = o["power"] == "off"
    return ('<form class="power" method="post" action="display">%s<input type="hidden" name="n" value="%d">'
            '<input type="hidden" name="on" value="%d"><button class="%s">%s</button> '
            '<a class="button small secondary" href="remote/%d">Remote</a>%s</form>' %
            (hidden, o["n"], 1 if off else 0, "small" if off else "secondary small",
             "Turn screen on" if off else "Turn screen off", o["n"],
             ' <span class="hint">Turned off: it stays off until turned on here.</span>' if off else ""))


def output_card(o, hidden, shared):
    """An output's card: its status, and its settings folded away (shared: what all output cards use)."""
    n = o["n"]
    link = "disabled" if not o["enabled"] else (o["link"] + (" " + o["mode"] if o["mode"] else ""))
    badge = '<span class="badge%s">%s</span>' % (" on" if o["link"] == "connected" and o["enabled"] else "",
                                                 esc(link))
    status = output_status(o)  # (preview and state, details folded away)
    return (
        '<section class="card" id="out%d" data-pane="outputs"><h2>Output %d &middot; %s %s</h2>%s'
        '<div class="screen">%s%s%s</div>%s'
        '<details class="cfg" id="out%d-cfg"><summary>Settings</summary>'
        '<form method="post" action="output">%s<input type="hidden" name="n" value="%d">'
        '<label class="check"><input type="checkbox" name="enabled" value="1"%s> Enabled '
        '<span class="hint">(off: no NDI is received and this HDMI port is switched off)</span></label>'
        '<h3 class="group">Source</h3><div class="row">'
        '<div><label>Stream name</label><input type="text" id="stream-%d" name="stream" '
        'value="%s" placeholder="%s" maxlength="159"></div><div><label>Source IP</label>'
        '<input type="text" id="source_ip-%d" name="source_ip" value="%s" placeholder="Any" maxlength="15">'
        '</div><div><label>Backup stream (optional)</label><input type="text" name="backup" value="%s" '
        'placeholder="None" maxlength="200"></div>'
        '<div><label>Receive quality</label><select name="bandwidth">%s</select></div>'
        '<div><label>From other PiNDIs</label><select name="via">%s</select></div></div>'
        '<label class="check"><input type="checkbox" name="low_delay" value="1"%s> Lowest delay '
        '<span class="hint">(lip sync: always Full NDI, fast frame pacing)</span></label>'
        '<p class="hint">Empty stream name = %s, empty IP = any host.</p>%s%s'
        '<h3 class="group">Picture</h3><div class="row">'
        '<div><label>Display mode</label><select name="display_mode">%s</select></div>'
        '<div><label>Rotation</label><select name="rotate">%s</select></div>'
        '<div><label>Mirror</label><select name="mirror">%s</select></div>'
        '<div><label>Brightness</label><select name="brightness">%s</select></div>'
        '<div><label>Frame pacing</label><select name="pacing">%s</select></div>'
        '<div><label>Display off without video</label><select name="standby">%s</select>'
        '<label class="check"><input type="checkbox" name="cec" value="1"%s> Also switch the TV off '
        'and on (HDMI-CEC)</label></div></div>%s'
        '<h3 class="group">Sound</h3><div class="row">'
        '<div><label>Audio output</label><select name="audio">%s</select></div>'
        '<div><label>Audio delay (ms)</label><input type="number" name="audio_delay" min="20" max="1000" '
        'step="10" value="%s"></div></div>%s%s'
        '<button>Save output %d</button> '
        '<button class="secondary" formaction="identify" name="identify" value="1">Identify</button> '
        '<button class="secondary" name="reset" value="1">Reset to default</button></form></details>%s</section>' %
        (n, n, esc(o["connector"]), badge, mix_note(n, shared["mix_roles"], shared["mix_names"]),
         status[0], "" if n in shared["mix_roles"] else show_picker(o, hidden, shared["ov_srcs"]),
         power_form(o, hidden), status[1],
         n, hidden, n,
         " checked" if o["enabled"] else "",
         n, esc(o["stream"]), esc(default_out_stream(n)), n, esc(o["source_ip"]), esc(o["backup"]),
         options(BANDWIDTHS, o["bandwidth"]), options(VIAS, o["via"]), " checked" if o["low_delay"] else "",
         esc(default_out_stream(n)),
         more('A source IP is also searched directly, so senders on other subnets work. The backup plays '
              'while the main stream is unavailable. The low-bandwidth preview is a small (typically '
              '640&times;360) stream every sender provides, for slow networks. From other PiNDIs: '
              'Automatic takes the H.264 over SRT a PiNDI sender offers instead of its NDI (a few Mbit/s '
              'instead of 100 or more, decoded in hardware) where this device has the hardware decoder '
              '(Pi 3 or 4), and goes back to NDI by itself when that fails; NDI only never does; H.264 over '
              'SRT only shows nothing from a sender that doesn&#39;t offer it. Lowest delay: '
              'for screens and projectors where the picture must keep up with the live sound (lip sync), '
              'whatever is set for those two and for frame pacing. Also put the projector or TV in its game '
              'or low-latency mode, and send 60 fps from the camera. '
              'An H.264 RTP stream instead of '
              'NDI: <code>rtp://&lt;multicast group&gt;:&lt;port&gt;</code>, or <code>rtp://:&lt;port&gt;</code> '
              'for one sent to this device. An SRT stream: <code>srt://&lt;sender&gt;:&lt;port&gt;</code> calls '
              'the sender (another PiNDI, OBS, ffmpeg, an encoder), <code>srt://:&lt;port&gt;</code> waits for '
              'it to call; add <code>?passphrase=...</code> if it is encrypted, '
              '<code>&amp;latency=&lt;ms&gt;</code> for a slow network. Backup and receive quality are for '
              'NDI only.'), overlay_box(o, shared["ov_srcs"]),
         options(mode_choices(o), o["mode_setting"]),
         options(ROTATIONS, o["rotate"]), options(MIRRORS, o["mirror"]),
         options(BRIGHTNESSES, o["brightness"]), options(PACINGS, o["pacing"]),
         options(STANDBYS, o["standby"]), " checked" if o["cec"] else "",
         more('180&deg; is for ceiling mounting, mirror for rear projection. With the display switched off '
              'the monitor goes to sleep; it comes back on as soon as the stream appears (not after Turn screen '
              'off, which lasts until Turn screen on). Brightness lightens '
              'or darkens the mid-tones; black and white stay as they are. Smooth frame pacing shows every '
              'frame for the same number of refreshes, timed by when the sender captured it, so motion does '
              'not judder (experimental: it can drop frames on a Pi 3).'),
         options(audio_choices(), o["audio_out"]), esc(o["audio_delay"]),
         more('The delay is the least used; it is raised automatically when a sender&#39;s audio arrives '
              'unevenly. The picture appears about 25 ms after it arrives.'), remote_box(o), n,
             cec_editor(o, hidden, shared["cec_cfg"], shared["cec_srcs"])))


def sources_card(outs, srcs):
    """The NDI sources on the network (each output's Show picker switches to one)."""
    if not srcs or not outs:
        return ""
    return ('<details class="card" id="sources" data-pane="outputs"><summary><h2>NDI sources on the network '
            '<span class="badge">%d</span></h2></summary><table>%s</table></details>' %
            (len(srcs), "".join('<tr><td>%s</td><td>%s</td></tr>' % (esc(s["name"]), esc(s["ip"])) for s in srcs)))
