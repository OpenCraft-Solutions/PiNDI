"""Each display output's settings in /etc/default/pindi and their defaults."""
from .util import SERIAL


def default_out_stream(n):
    return "OUT_%s" % SERIAL if n == 1 else "OUT_%s_%d" % (SERIAL, n)


def default_in_stream(n):
    return "IN_%s" % SERIAL if n == 1 else "IN_%s_%d" % (SERIAL, n)


def out_setting(env, n, key, default=""):
    """PINDI_OUT<n>_<KEY>, falling back to the original single-output key for output 1."""
    v = env.get("PINDI_OUT%d_%s" % (n, key))
    if v is None and n == 1:
        v = env.get("PINDI_" + key)
    return v if v else default


def via_of(env, n):
    """PINDI_OUT<n>_VIA (PINDI_VIA for all), how streams from other PiNDIs come: auto, ndi or srt."""
    t = out_setting(env, n, "VIA", env.get("PINDI_VIA") or "auto").lower()
    return t if t in ("auto", "ndi", "srt") else "auto"
