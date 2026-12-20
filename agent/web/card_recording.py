"""The Inputs tab's recording card: the USB drive, what is recorded, its settings."""
from .recording import recording
from .util import esc
from .widgets import more


def recording_card(hidden):
    rec = recording()
    rec_rows = "".join(
        '<dt>%s</dt><dd><span data-k="in%d.rec" class="state%s">%s</span></dd>' %
        (esc(i["name"]), i["slot"], " playing" if i["state"].startswith("recording") else "", esc(i["state"]))
        for i in rec["inputs"])
    rec_inputs = "".join(
        '<label class="check"><input type="checkbox" name="rec_%d" value="1"%s> %s%s</label>' %
        (i["slot"], " checked" if i["record"] else "", esc(i["name"]),
         "" if i["enabled"] else ' <span class="hint">(switched off on its card: not captured)</span>')
        for i in rec["inputs"]) or '<p class="hint">No inputs set up yet.</p>'
    eject = ""
    if rec["drive"]:
        eject = ('<form method="post" action="/recording/eject" data-confirm="Stop recording and unmount the drive? '
                 'Recording starts again when a drive is plugged in.">%s<button class="secondary">Stop recording and '
                 'eject the drive</button></form>' % hidden)
    return (
        '<section class="card" id="recording" data-pane="inputs"><h2>Recording to a USB drive</h2>'
        '<dl><dt>State</dt><dd><span data-k="rec.state" class="state">%s</span></dd>'
        '<dt>Drive</dt><dd data-k="rec.drive">%s</dd>%s</dl>%s'
        '<details class="cfg" id="rec-cfg"><summary>Settings</summary>'
        '<form method="post" action="/recording">%s'
        '<label class="check"><input type="checkbox" name="on" value="1"%s> Record automatically when a USB drive is '
        'plugged in</label>'
        '<h3 class="group">Inputs to record</h3>%s'
        '<div class="row"><div><label>Video bit rate (kbit/s)</label><input type="number" name="kbps" min="2000" '
        'max="25000" step="500" value="%s" placeholder="Automatic"><span class="hint block">Automatic: about 10 '
        'Mbit/s at 1080p30, 4.5 GB an hour.</span></div></div>'
        '<button>Save recording settings</button></form></details></section>' %
        (esc(rec["state"]), esc(rec["drive_text"]), rec_rows,
         more('Each input is recorded as H.264 video with its sound (uncompressed PCM, SMPTE 302M) in an MPEG '
              'transport stream: <code>PiNDI/&lt;date&gt;_&lt;time&gt;_&lt;input&gt;.ts</code> on the drive. VLC and '
              'ffmpeg play them; for an editor, convert first, e.g. <code>ffmpeg -i in.ts -c:v copy -c:a pcm_s16le '
              'out.mov</code>. Recording starts by itself when the drive is plugged in (also at power-up) and the '
              'input has a picture. Just pull the plug when you are done: the file is saved every second, so at '
              'most the last second is lost, and the drive is checked and repaired the next time it is plugged '
              'in. A new file starts every 30 minutes (FAT32 drives hold files up to 4 GB), and whenever the '
              'picture comes back after the HDMI source was unplugged. When the drive is nearly full, recording '
              'stops. exFAT, FAT32, NTFS and ext4 drives work. Without network time the clock (and the file '
              'names) can be off after a power cut; files are never overwritten. The Pi&#39;s one H.264 encoder '
              'manages about 1080p30 in all: an input sent as NDI|HX, RTP or SRT shares it with its recording.') +
         eject, hidden, " checked" if rec["on"] else "", rec_inputs, esc(rec["kbps"])))
