"""What this device can encode and send: H.264 encoders, NDI|HX, SRT."""
import os

from .util import read_text


def h264_encoder():
    """The Pi's hardware H.264 encoder (Pi 3/4) is there."""
    base = "/sys/class/video4linux"
    try:
        return any(read_text(os.path.join(base, d, "name")).strip() == "bcm2835-codec-encode"
                   for d in os.listdir(base))
    except OSError:
        return False


def hx_send_available():
    """Sending NDI|HX needs the NDI Advanced SDK and the Pi's hardware H.264 encoder (Pi 3/4)."""
    return os.path.exists("/usr/local/lib/libndi_advanced.so") and h264_encoder()


CODECS = [("speedhq", "Full NDI (SpeedHQ)"), ("hx", "NDI|HX (H.264, hardware encoder)"),
          ("rtp", "H.264 RTP (hardware encoder, no NDI)"), ("srt", "H.264 SRT (hardware encoder, no NDI)")]


H264_CODECS = ("rtp", "srt")  # sent by this device itself, through the hardware encoder


def srt_available():
    """libsrt is installed (install.sh adds it when it can): SRT streams can be sent and shown."""
    return any(os.path.exists(os.path.join(d, n)) for d in ("/usr/lib/aarch64-linux-gnu", "/usr/lib/arm-linux-gnueabihf",
                                                            "/usr/lib/x86_64-linux-gnu", "/usr/lib")
               for n in ("libsrt-gnutls.so.1.5", "libsrt.so.1.5", "libsrt-openssl.so.1.5", "libsrt-gnutls.so.1.4",
                         "libsrt.so.1.4"))
