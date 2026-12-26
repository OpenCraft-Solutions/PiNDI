"""An input card's stream fields: the codec and its address, the SRT offer, and where to watch it."""
import collections
import re
import urllib.parse

from .encoders import CODECS
from .ndi_config import ndi_evaluation
from .streams import srt_url
from .util import esc
from .widgets import more, options


# What this device can send an input as, and its address (for the links shown). dashboard() finds it out.
Sending = collections.namedtuple("Sending", "hx h264 srt ip")


def codec_field(i, sending):
    """Codec choice, only where H.264 can be sent (else Full NDI, nothing to choose)."""
    if not sending.h264:
        return ""
    codec = i.get("codec", "speedhq")
    choices = [c for c in CODECS if (c[0] != "hx" or sending.hx or codec == "hx") and
               (c[0] != "srt" or sending.srt or codec == "srt")]
    hint, warn = "", ""
    if sending.hx:
        hint = ('NDI|HX: H.264 from the Pi&#39;s hardware encoder &ndash; far less CPU and bandwidth; receivers '
                'need NDI|HX support (NDI Tools, vMix, OBS...). ')
        if ndi_evaluation():
            warn = ('Without an NDI Advanced SDK licence (System, Device settings) the video of an NDI|HX stream '
                    'stops after 30 minutes; the sound goes on.')
    hint += ('H.264 RTP: the same hardware H.264, as a standard RTP stream instead of NDI &ndash; no licence, '
             'low delay, a few Mbit/s, for a wired local network. H.264 SRT: the same over SRT, which sends '
             'lost packets again &ndash; for Wi-Fi, other networks and the internet, optionally encrypted. '
             'Neither is found by NDI discovery: see the address below.')
    if not sending.srt:
        warn += (' SRT needs libsrt: run install.sh on this device with internet access.')
    return ('<div><label>Codec</label><select name="codec">%s</select>%s%s</div>'
            '<div class="rtp-only"><label>RTP destination</label><input type="text" name="rtp_dest" value="%s" '
            'placeholder="e.g. 239.255.0.1:5004" maxlength="21"><span class="hint block">A multicast group or '
            'one receiver&#39;s address.</span>%s</div>'
            '<div class="srt-only"><label>SRT address</label><input type="text" name="srt_url" value="%s" '
            'placeholder="srt://:9000" maxlength="255"><span class="hint block"><code>srt://:9000</code> to '
            'wait for receivers, <code>srt://&lt;receiver&gt;:9000</code> to call one.</span>%s</div>'
            '<div class="h264-only"><label>Bit rate (kbit/s)</label><input type="number" name="kbps" '
            'min="500" max="25000" step="100" value="%s" placeholder="Automatic"><span class="hint block">'
            'Automatic: about 6 Mbit/s at 1080p30.</span></div>%s' %
            (options(choices, codec), '<span class="hint block warn">%s</span>' % warn.strip() if warn else "",
             more(hint), esc(i.get("rtp_dest", "")),
             more('A multicast group (239.x.x.x:port) that any number of receivers join, or one receiver&#39;s '
                  'address. Another PiNDI shows it with the stream <code>rtp://239.255.0.1:5004</code> '
                  '(<code>rtp://:5004</code> when sent to its own address). Audio goes to port + 2.'),
             esc(i.get("srt_url", "")),
             more('<code>srt://:9000</code>: receivers call this device on port 9000 (up to 8; another PiNDI '
                  'shows it with the stream <code>srt://%s:9000</code>, VLC opens the same address). '
                  '<code>srt://&lt;receiver&gt;:9000</code>: this device calls that receiver. Add '
                  '<code>?passphrase=&lt;10-79 characters&gt;</code> to encrypt, <code>&amp;latency=&lt;ms&gt;'
                  '</code> for a slow or far network (default 120).' %
                  (esc(sending.ip) if sending.ip else "&lt;this device&gt;")),
             esc(i.get("kbps", "")), offer_field(i, sending)))


def offer_field(i, sending):
    """An NDI input's offer of H.264 over SRT to PiNDI decoders (needs libsrt, as the encoder above)."""
    if not sending.srt:
        return ""
    return ('<div class="ndi-only"><label class="check"><input type="checkbox" name="offer_srt" value="1"%s> '
            'Offer H.264 over SRT to PiNDI decoders</label>%s</div>' %
            (" checked" if i.get("offer_srt", True) else "",
             more('Other PiNDIs showing this stream take it as H.264 over SRT instead of NDI, by themselves: '
                  'a few Mbit/s each instead of 100 or more, decoded in hardware (a Pi 3 or 4 decoder). '
                  'Other NDI receivers (OBS, vMix...) see no difference. The H.264 is only encoded while a '
                  'PiNDI takes it (up to 8 at once; more get NDI), on port %d, at about 6 Mbit/s for 1080p30.' %
                  (9100 + (i.get("slot") or 1)))))


def watch_line(i, sending):
    """Where receivers find an RTP or SRT input (NDI ones are found by name): the address to open."""
    if not (i["enabled"] and i["slot"]) or i.get("codec") not in ("rtp", "srt"):
        return ""
    links = []
    if i["codec"] == "rtp":
        m = re.match(r"^(\d+)\.[\d.]+:(\d+)$", i.get("rtp_dest", ""))
        if i.get("sdp"):
            links.append('<a href="/in%d.sdp">SDP file</a> for VLC, ffmpeg or OBS' % i["slot"])
        if m:
            multicast = 224 <= int(m.group(1)) <= 239
            url = "rtp://%s" % i["rtp_dest"] if multicast else "rtp://:%s" % m.group(2)
            links.append("another PiNDI: <code>%s</code>%s" % (
                esc(url), "" if multicast else " on %s" % esc(i["rtp_dest"].rsplit(":", 1)[0])))
    else:
        try:
            u = srt_url(i.get("srt_url", ""))
        except ValueError:
            u = None
        if not u or not u["listen"]:
            return ""  # it calls the receiver, which listens: nothing to open
        url = "srt://%s:%d" % (sending.ip, u["port"]) if sending.ip else ""
        if url and u["streamid"]:
            url += "?streamid=" + urllib.parse.quote(u["streamid"], safe="")
        links.append("%s in VLC, ffmpeg, OBS or another PiNDI%s" % (
            '<a href="%s">%s</a>' % (esc(url), esc(url)) if url else
            "<code>srt://&lt;this device&gt;:%d</code>" % u["port"],
            " (encrypted: give the receiver the passphrase)" if u["passphrase"] else ""))
    return "<p>Watch it: %s</p>" % " &middot; ".join(links) if links else ""
