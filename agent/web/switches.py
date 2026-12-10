"""Live switches for the player (in /run/pindi-ctl): output changes, Identify."""
from .config import CTL_DIR
from .hostname import device_name
from .network import live_network
from .outputs import outputs
from .util import SERIAL, write_atomic


def write_switch(n, stream, source_ip, backup):
    """Tell the running player to switch output n to another stream (see switch_poll in the player)."""
    write_atomic("%s/out%d.source" % (CTL_DIR, n),
                 "stream=%s\nsource_ip=%s\nbackup=%s\n" % (stream, source_ip, backup))


def act_identify(form):
    """Big "Output n / device name / IP" on that screen (0 = all) for 15 s."""
    try:
        n = int(form.get("n", "0"))
    except ValueError:
        n = 0
    outs = {o["n"]: o for o in outputs()}
    if n and n not in outs:
        return ("err", "Unknown output.")
    lines = ["Output %d" % n if n else device_name(), device_name() if n else "",
             "IP %s" % (live_network()["address"] or "-"),
             "%s · serial %s" % (outs[n]["connector"], SERIAL) if n else "Serial %s" % SERIAL]
    text = "\n".join(l for l in lines if l)
    write_atomic(CTL_DIR + "/identify", "%d\n%s\n" % (n, text))
    return ("ok", "%s shows its name for 15 seconds." % ("Output %d" % n if n else "Every output"))
