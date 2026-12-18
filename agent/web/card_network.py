"""The Settings tab's network cards: the wired network and Wi-Fi."""
import ipaddress

from .config import ROLLBACK_SECONDS
from .network import ether_interfaces, live_network, network_managed, read_network_config
from .util import esc, IS_PI
from .widgets import more, options
from .wifi import countries, timezone_country, wifi_enabled, wifi_needs_reboot, wifi_state_text


def network_card(hidden, net):
    """DHCP or a static address (applied with a rollback unless kept), and NTP servers."""
    if not network_managed():
        return ('<section class="card" id="network" data-pane="settings"><h2>Network</h2><p class="hint">This PC\'s '
                'network is set up in its operating system (the installer left it as it was), so it is changed '
                'there. The current IP is shown on the splash screen.</p></section>')
    cfg = read_network_config()
    wired = net if net["iface"] in ether_interfaces() else live_network(wifi=False)  # this card is the cable's
    fill = cfg if not cfg["dhcp"] else {"address": wired["address"], "prefix": wired["prefix"],
                                         "gateway": wired["gateway"], "dns": wired["dns"]}
    mask = ""
    if fill["prefix"]:
        try:
            mask = str(ipaddress.IPv4Network("0.0.0.0/%s" % fill["prefix"]).netmask)
        except ValueError:
            pass
    return (
        '<section class="card" id="network" data-pane="settings"><h2>Network</h2><form method="post" action="/network">%s'
        '<div class="radio"><label><input type="radio" name="mode" value="dhcp" %s> Automatic (DHCP)</label>'
        '<label><input type="radio" name="mode" value="static" id="mode-static" %s> Static IP</label></div>'
        '<div id="static-fields"><div class="row"><div><label>IP address</label>'
        '<input type="text" name="address" value="%s" placeholder="192.168.1.50"></div>'
        '<div><label>Subnet mask</label><input type="text" name="netmask" value="%s" placeholder="255.255.255.0"></div>'
        '<div><label>Gateway</label><input type="text" name="gateway" value="%s" placeholder="192.168.1.1"></div>'
        '<div><label>DNS servers</label><input type="text" name="dns" value="%s" placeholder="192.168.1.1, 1.1.1.1">'
        '</div></div></div>'
        '<label>NTP time servers (optional)</label><input type="text" name="ntp" value="%s" '
        'placeholder="e.g. 192.168.1.1 or time.example.com">'
        '<p class="hint">After applying, open the device at its new address within %d seconds and press '
        '<b>Keep</b>, otherwise the previous settings come back.</p>%s'
        '<button>Apply network settings</button></form></section>' %
        (hidden, "checked" if cfg["dhcp"] else "", "" if cfg["dhcp"] else "checked",
         esc(fill["address"]), esc(mask), esc(fill["gateway"]), esc(", ".join(fill["dns"])),
         esc(", ".join(cfg["ntp"])), ROLLBACK_SECONDS,
         more('The current IP is always shown on the splash screen. For time, the public pool.ntp.org servers '
              'are always tried as well; add a local server for sites without internet access. An accurate clock '
              'is needed for the sender &rarr; screen latency figure.')))


def wifi_card(hidden, secrets):
    """Wi-Fi on or off and the network it joins (the configuration, root's, comes from the broker). A PC: its
    operating system's (its Wi-Fi isn't wlan0, nor switched off in config.txt)."""
    if not IS_PI:
        return ('<section class="card" id="wifi" data-pane="settings"><h2>Wi-Fi</h2><p class="hint">On a PC, Wi-Fi '
                'is set up in the operating system. Use a wired network for NDI.</p></section>')
    wifi = secrets["wifi"]
    wifi_on = wifi_enabled()
    country = wifi["country"] or timezone_country()
    ssids = secrets["ssids"]
    reboot = ""
    if wifi_needs_reboot():
        reboot = ('<form method="post" action="/reboot" data-confirm="Reboot the device now?">%s'
                  '<button class="secondary">Reboot now</button></form>' % hidden)
    return (
        '<section class="card" id="wifi" data-pane="settings"><h2>Wi-Fi</h2><dl><dt>Status</dt><dd>%s</dd></dl>'
        '<form method="post" action="/wifi">%s'
        '<label class="check"><input type="checkbox" name="enabled" value="1"%s> Wi-Fi on <span class="hint">'
        '(off: the Wi-Fi hardware is switched off, so the device starts faster)</span></label>'
        '<div class="row"><div><label>Network name (SSID)</label><input type="text" name="ssid" value="%s" '
        'maxlength="32" list="wifi-ssids" autocomplete="off"><datalist id="wifi-ssids">%s</datalist></div>'
        '<div><label>Password</label><input type="password" name="password" autocomplete="new-password" '
        'maxlength="64" placeholder="%s"></div>'
        '<div><label>Country</label><select name="country">%s</select></div></div>'
        '<label class="check"><input type="checkbox" name="open" value="1"%s> Open network (no password)</label>'
        '%s<button>Save Wi-Fi settings</button></form>%s</section>' %
        (wifi_state_text(), hidden, " checked" if wifi_on else "", esc(wifi["ssid"]),
         "".join('<option value="%s">' % esc(s) for s in ssids),
         "Saved &ndash; leave empty to keep it" if wifi["psk"] else "",
         options(([] if country else [("", "Choose...")]) + [(c, esc(n)) for c, n in countries()], country),
         " checked" if wifi_on and wifi["ssid"] and not wifi["psk"] else "",
         more('The address comes from DHCP. When both are connected the wired network is preferred. NDI video '
              'over Wi-Fi is unreliable: use it for this page, or where no cable reaches. Switching Wi-Fi on for '
              'the first time needs a reboot.%s' % (" Networks nearby are offered in the name field." if ssids
                                                    else "")), reboot))
