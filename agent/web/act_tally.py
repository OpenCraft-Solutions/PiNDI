"""The form for tally from a switcher (TSL UMD)."""
from .choices import OFFER_PORTS
from .env import read_env, write_env
from .inputs import configured_inputs
from .output_settings import out_setting
from .services import restart_sender
from .streams import own_ports
from .tally import tally_settings
from .util import FormError, later, log


def port_user(env, port):
    """Who receives on this port already, None if nobody."""
    if port in OFFER_PORTS:
        return "This device's streams to other PiNDIs"
    for m in range(1, 9):
        if out_setting(env, m, "ENABLED") != "0" and port in own_ports(out_setting(env, m, "STREAM")):
            return "Output %d" % m
    for slot, s in configured_inputs(env).items():
        if s.get("ENABLED") == "1" and s.get("CODEC") == "srt" and port in own_ports(s.get("SRT_URL", "")):
            return "Input %d" % slot
    return None


def act_tally(form):
    env = read_env()
    try:
        new = tally_settings(form, lambda port: port_user(env, port))
    except FormError as e:
        return ("err", str(e))
    write_env(new)
    port = new["PINDI_TALLY_PORT"]
    log("tally: %s" % ("TSL UMD on port %s" % port if port else "no switcher"))
    later(0.5, restart_sender)
    if not port:
        return ("ok", "Tally from a switcher is off.")
    if not any(s.get("TALLY") for s in configured_inputs(env).values()):
        return ("ok", "Listening for tally on port %s. Now give each input its tally address." % port)
    return ("ok", "Listening for tally on port %s." % port)
