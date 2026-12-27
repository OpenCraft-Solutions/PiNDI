"""An input card's capture fields: mode, audio and its timing, picture levels, deflicker, camera settings."""
from .choices import ANTIFLICKERS, AUDIO_SYNCS, DEFLICKER_STRENGTHS, DEFLICKERS, RANGES, SHUTTERS
from .csi import csi_audio
from .env import read_env
from .input_stream_fields import codec_field
from .widgets import more, options


def capture_fields(i, sending, cap_choices):
    """The fields for this kind of input: an HDMI bridge with or without its sound wired, or a USB device."""
    picture = ('<div><label>Picture</label><p class="hint">Whatever the HDMI source sends (shown in the '
               'status).</p>%s</div>' % more('The source is offered only the modes this connector&#39;s CSI-2 '
                                             'lanes can carry: up to 1080p60 with 4 lanes, 1080p30 with 2.'))
    timing = more('%s audio clock runs a little fast or slow, which receivers eventually catch up on by '
                  'dropping audio. In step with this Pi&#39;s clock avoids that.' %
                  ("The bridge&#39;s (the HDMI source&#39;s)" if i.get("csi") else "A capture card&#39;s"))
    deflicker = ('<div><label>Deflicker</label><select name="deflicker">%s</select>%s</div>'
                 '<div><label>Deflicker strength</label><select name="deflicker_strength">%s</select></div>' %
                 (options(DEFLICKERS, i["deflicker"]),
                  more('Evens out flicker from LED lights (Christmas lights, LED stage and house lights) in the '
                       'picture this device sends: each part of the picture is held to its own recent '
                       'brightness. <b>Fast flicker</b> averages over a quarter of a second, <b>Slow strobe</b> '
                       'over one and a half, <b>Very slow strobe</b> over three: choose one longer than a '
                       'pulse. <b>Normal</b> strength evens out mild flicker and lets any bigger change '
                       'through at once. <b>Strong</b> also flattens deep flicker, such as small lights '
                       'that nearly go out between flashes; a real change gets through after about 0.15 s. '
                       '<b>Maximum</b> corrects even more, but real changes of up to three quarters take up '
                       'to the whole averaging time to come through. Slow or partial changes may lag: best '
                       'on cameras that don&#39;t move. It can&#39;t remove dark bands that roll through the '
                       'picture, and costs CPU (on a Pi 3, fewer frames). The status shows how much it '
                       'evens out.'),
                  options(DEFLICKER_STRENGTHS, i["deflicker_strength"])))
    camera = (
        '<div><label>Anti-flicker (USB cameras)</label><select name="antiflicker">%s</select></div>'
        '<div><label>Shutter (USB cameras)</label><select name="shutter">%s</select>%s</div>' %
        (options(ANTIFLICKERS, i["antiflicker"]), options(SHUTTERS, i["shutter"]),
         more('For webcams and USB PTZ cameras: the camera&#39;s own cure for flicker from LED lights, set at '
              'every start. <b>Anti-flicker</b> keeps automatic exposure to flicker-free times. A fixed '
              '<b>shutter</b> is surer: 1/60 s takes in whole flicker cycles of lights on 60 Hz power, 1/120 s '
              'too for most LEDs but not cheap ones that flicker at 60 Hz (use 1/60 or 1/30 s). A shutter '
              'longer than a frame (1/30 s at 60 fps) can lower the frame rate, and with a fixed shutter the '
              'camera no longer adjusts to the light. HDMI capture cards have none of this: set the camera '
              'itself. The status shows what the camera took. The camera&#39;s own setting leaves it as it '
              'is (e.g. as set in a PTZ camera&#39;s menu).')))
    if i.get("csi") and i["csi"] == csi_audio(read_env()):  # the HDMI source sets the mode; sound over I2S
        fields = ('%s%s<div><label>Audio</label><select name="audio">%s</select><span class="hint block">48 kHz '
                  'stereo (the source is offered nothing else).</span></div>'
                  '<div><label>Audio timing</label><select name="audio_sync">%s</select>%s</div>%s' %
                  (picture, codec_field(i, sending), options([("auto", "From the bridge (I2S)"), ("off", "Off")],
                                                    i["audio_setting"]),
                   options(AUDIO_SYNCS, i["audio_sync"]), timing, deflicker))
    elif i.get("csi"):  # the bridge's sound isn't wired to the Pi
        fields = ('%s%s<div><label>Audio</label><p class="hint">None: wire the bridge&#39;s audio to the Pi and '
                  'choose it under Camera connectors, HDMI audio (I2S).</p>'
                  '<input type="hidden" name="audio" value="off"></div>%s' % (picture, codec_field(i, sending), deflicker))
    else:
        fields = (
            '<div><label>Capture mode</label><select name="mode">%s</select></div>%s'
            '<div><label>Audio</label><select name="audio">%s</select></div>'
            '<div><label>Audio timing</label><select name="audio_sync">%s</select>%s</div>'
            '<div><label>Picture levels</label><select name="range">%s</select><span class="hint block">Change '
            'only if shadows look grey and washed out.</span></div>%s%s' %
            (options(cap_choices, i["mode"]), codec_field(i, sending),
             options([("auto", "From the device (USB audio)"), ("off", "Off")], i["audio_setting"]),
             options(AUDIO_SYNCS, i["audio_sync"]), timing, options(RANGES, i["range"]), deflicker, camera))
    return fields
