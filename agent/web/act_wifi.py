"""The Wi-Fi form: switching Wi-Fi on or off and the network it joins."""
import os
import re

from .util import IS_PI, later, log, write_atomic
from .wifi import (apply_wifi, countries, read_wifi_config, render_wifi_config, set_wifi_overlay, WIFI_CONF,
                   WIFI_DROPIN, wifi_enabled, WIFI_IFACE, WIFI_NETWORK_FILE, wifi_present, wifi_psk, WIFI_WANTS)


def act_wifi(form):
    if not IS_PI:  # a PC's Wi-Fi is its operating system's (see wifi_card)
        return ("err", "On a PC, Wi-Fi is set up in the operating system.")
    on = form.get("enabled") == "1"
    if not on:
        if not wifi_enabled():
            return ("ok", "Wi-Fi is off.")
        os.remove(WIFI_WANTS)
        set_wifi_overlay(False)
        if wifi_present():
            later(0.5, apply_wifi, False)
        log("wifi: off")
        return ("ok", "Wi-Fi is off. The Wi-Fi hardware is switched off completely at the next reboot.")
    ssid, passphrase = form.get("ssid", "").strip(), form.get("password", "")
    country = form.get("country", "")
    if not 1 <= len(ssid.encode()) <= 32 or any(ord(c) < 32 for c in ssid):
        return ("err", "Enter the Wi-Fi network name (at most 32 characters).")
    if country not in dict(countries()):
        return ("err", "Choose the country the device is used in (it sets the allowed Wi-Fi channels).")
    old = read_wifi_config()
    if form.get("open"):
        psk = ""
    elif passphrase:
        if not (8 <= len(passphrase) <= 63 and all(32 <= ord(c) < 127 for c in passphrase)) and \
                not re.match(r"^[0-9a-fA-F]{64}$", passphrase):
            return ("err", "A Wi-Fi password has 8 to 63 characters (letters, digits and symbols).")
        psk = wifi_psk(ssid, passphrase)
    elif ssid == old["ssid"] and old["psk"]:
        psk = old["psk"]  # empty password field: keep the stored key
    else:
        return ("err", "Enter the password of %s (or tick \"Open network\" if it has none)." % ssid)
    write_atomic(WIFI_CONF, render_wifi_config(ssid, psk, country), 0o600)
    write_atomic(WIFI_NETWORK_FILE, "# Written by the PiNDI web interface.\n[Match]\nName=%s\n\n[Network]\n"
                                    "DHCP=yes\n\n[DHCPv4]\nClientIdentifier=mac\n# Wired stays the preferred "
                                    "route.\nRouteMetric=2048\n\n[IPv6AcceptRA]\nRouteMetric=2048\n" % WIFI_IFACE)
    # The Pi OS image keeps Wi-Fi blocked until a country is set; systemd-rfkill restores that block at boot.
    os.makedirs(os.path.dirname(WIFI_DROPIN), exist_ok=True)
    write_atomic(WIFI_DROPIN, "# Written by the PiNDI web interface.\n[Service]\n"
                              "ExecStartPre=-/usr/sbin/rfkill unblock wifi\n")
    for name in os.listdir("/var/lib/systemd/rfkill") if os.path.isdir("/var/lib/systemd/rfkill") else []:
        if name.endswith(":wlan"):
            write_atomic("/var/lib/systemd/rfkill/" + name, "0\n")
    if not wifi_enabled():
        os.makedirs(os.path.dirname(WIFI_WANTS), exist_ok=True)
        os.symlink("/lib/systemd/system/wpa_supplicant@.service", WIFI_WANTS)
    set_wifi_overlay(True)
    log("wifi: on, network %s, country %s%s" % (ssid, country, "" if psk else ", open"))
    if not wifi_present():
        return ("warn", "Wi-Fi settings saved. Reboot the device to switch the Wi-Fi hardware on; it then "
                        "connects to %s." % ssid)
    later(0.5, apply_wifi, True)
    return ("ok", "Connecting to %s. The status below shows the result after a few seconds (reload the page)."
            % ssid)
