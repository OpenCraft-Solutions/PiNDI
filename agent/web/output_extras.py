"""The parts of an output's card for its overlay, the TV remote and the mixer."""
from .cec import CEC_ACTIONS, cec_key_name, cec_status
from .util import esc
from .widgets import more, options

CEC_FORWARDS = [("1", "Control the device the picture comes from"), ("0", "Do nothing")]


def cec_row(i, k, list_id):
    """One button mapping of the remote's editor (k None: the template for a new one)."""
    action = k["action"] if k else "next"
    hide = "" if action == "source" else " hidden"
    return ('<div class="cec-row"><input type="hidden" name="key_%s" value="%s"><span class="cec-key">%s</span>'
            '<select name="action_%s" aria-label="Action">%s</select>'
            '<input type="text" class="cec-src" name="stream_%s" value="%s" list="%s" placeholder="Stream name" '
            'maxlength="159" aria-label="Stream"%s>'
            '<input type="text" class="cec-src" name="ip_%s" value="%s" placeholder="Any IP" maxlength="15" '
            'aria-label="Source IP"%s><span class="cec-btns"><button type="button" class="small secondary" '
            'data-cec-learn>Learn</button> <button type="button" class="small secondary" data-cec-remove>'
            'Remove</button></span></div>' % (
                i, "%02x" % k["code"] if k else "", esc(cec_key_name(k["code"])) if k else "No button yet",
                i, options(CEC_ACTIONS, action), i, esc(k["stream"] if k else ""), list_id, hide,
                i, esc(k["ip"] if k else ""), hide))


def cec_editor(o, hidden, cec_cfg, cec_srcs):
    """The remote's button mappings and channel list (only once the remote control is on)."""
    n = o["n"]
    if not (o["cec_remote"] and o["enabled"]):
        return ""
    cfg = cec_cfg.get(n, {"keys": [], "channels": []})
    list_id = "cec-src-%d" % n
    channels = "\n".join(c["stream"] + (" @ " + c["ip"] if c["ip"] else "") for c in cfg["channels"])
    return (
        '<details class="cfg" id="out%d-cec"><summary>Remote buttons</summary>'
        '<p class="status">Remote control: <span data-k="out%d.cec">%s</span></p>'
        '<form method="post" action="cec-remote" data-cec="%d">%s<input type="hidden" name="n" value="%d">'
        '<div class="cec-rows">%s</div><p class="hint cec-none"%s>No buttons mapped yet.</p>'
        '<button type="button" class="secondary" data-cec-add>Add mapping</button>'
        '<label>Channel list for Next / Previous (optional)</label>'
        '<textarea name="channels" rows="4" placeholder="Empty: the NDI sources on the network, A&ndash;Z">%s'
        '</textarea><p class="hint">One source per line, in order: an NDI stream name, optionally followed by '
        '<code> @ &lt;source IP&gt;</code>, or an <code>rtp://</code> or <code>srt://</code> address.</p>%s'
        '<button>Save remote buttons</button></form><datalist id="%s">%s</datalist>'
        '<template id="cec-row-%d">%s</template></details>' % (
            n, n, esc(cec_status(n)["text"]), n, hidden, n,
            "".join(cec_row(i, k, list_id) for i, k in enumerate(cfg["keys"])),
            " hidden" if cfg["keys"] else "", esc(channels),
            more('Add mapping waits 20 seconds for a button on the TV remote (meanwhile that button isn&#39;t passed '
                 'on to the source or acted on), then you choose what it does. '
                 'A button that never shows up is one the TV keeps for itself (often channel and volume). '
                 'Blank and Splash screen hold the picture back and silence the sound; press the button '
                 'again, or any source button, to get the picture back. Saved source goes back to the '
                 'stream in the settings above. Choices made with the remote last until the player '
                 'restarts: then the saved source plays again. Saving here restarts nothing.'),
            list_id, "".join('<option value="%s">%s</option>' % (esc(x["stream"]), esc(x["name"]))
                             for x in cec_srcs),
            n, cec_row("__i__", None, list_id)))


def remote_box(o):
    """Output settings: the remote control's opt-in (off by default; saving it restarts the player)."""
    return ('<h3 class="group">Remote control</h3><label class="check"><input type="checkbox" name="cec_remote" '
            'value="1"%s> Use the TV remote&#39;s buttons (HDMI-CEC)'
            '</label><label>Buttons you don&#39;t map</label><select name="cec_forward">%s</select>%s' % (
                " checked" if o["cec_remote"] else "", options(CEC_FORWARDS, "1" if o["cec_forward"] else "0"), more(
                'The TV passes some of its remote&#39;s buttons on, over HDMI-CEC, to the device on the input '
                'it shows (HDMI-CEC must be on in the TV&#39;s settings: Anynet+, SimpLink, Bravia Sync, ...). '
                'Which ones is up to the TV: usually the arrows, OK, the numbers, the colour and play buttons; '
                'rarely channel and volume. With this on, PiNDI tells the TV it is the source to show, so the '
                'TV may switch to its input. Map the buttons under Remote buttons once saved. The '
                'others go to the device the picture comes from, if it is an input of a PiNDI that passes them on '
                'to it: as a Bluetooth remote, or through a USB-CEC adapter (chosen there, under Control from the '
                'TVs&#39; remotes).')))


def overlay_box(o, ov_srcs):
    """Output settings: the overlay, a second NDI stream with transparency over the video."""
    n = o["n"]
    return ('<h3 class="group">Overlay</h3><div class="row"><div><label>Overlay stream (optional)</label>'
            '<input type="text" name="overlay" value="%s" placeholder="None" maxlength="159" list="ov-src-%d">'
            '</div><div><label>Overlay source IP</label><input type="text" name="overlay_ip" value="%s" '
            'placeholder="Any" maxlength="15"></div></div><datalist id="ov-src-%d">%s</datalist>%s' % (
                esc(o["overlay"]), n, esc(o["overlay_ip"]), n,
                "".join('<option value="%s">%s</option>' % (esc(x["stream"]), esc(x["name"]))
                        for x in ov_srcs),
                more('Graphics with transparency over the video: lower thirds, a logo, a score, from a sender '
                     'that gives its picture an alpha channel (CasparCG, vMix, OBS with the NDI plugin, '
                     'Resolume, NDI Tools). The sender says how transparent each pixel is: this is not a '
                     'chroma key, and a stream without an alpha channel is not shown. The display blends it, '
                     'so it costs no time on the picture, but receiving it costs as much as a second stream '
                     '(at 1080p60 that is a lot for a Pi 3 or 4: send graphics at 30 fps or less). It shows '
                     'over the video only, not over the splash, and keeps its own aspect ratio, full screen. '
                     'The sound is the main stream&#39;s. NDI only.')))


def mix_note(n, mix_roles, mix_names):
    """An output with a mixer role: what it shows instead of its own stream."""
    if n not in mix_roles:
        return ""
    return ('<p class="msg warn">Mixer mode: this output shows the %s (<a href="mixer">open the mixer</a>, '
            '<a href="#mixer">set up</a>). Its own stream settings below are not used.</p>' %
            esc(mix_names[mix_roles[n]].split(": ")[1]))
