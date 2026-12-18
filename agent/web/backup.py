"""Backing up, restoring and resetting the settings."""
import json
import os
import re
import time

from .cec import CEC_REMOTE_FILE, check_cec_remote, read_cec_remote, write_cec_remote
from .config import ENV_DEFAULTS, ENV_FILE, NDI_CONFIG, NETWORK_FILE, ROLLBACK_SECONDS
from .env import read_env, write_env
from .guard_store import guard_base, guard_lock, guard_save, GuardError
from .health import version
from .hostname import device_name, hostname_for, set_hostname
from .ndi_config import ndi_settings, read_ndi_config, write_ndi_config
from .network import NET, network_managed
from .schedule import os_update_time, reboot_time, set_os_update_time, set_reboot_time
from .services import restart_media
from .timezone import current_timezone, timezones
from .util import later, log, read_text, run, SERIAL, valid_name, write_atomic


BACKUP_FORMAT = "pindi-backup-1"


def backup_json():
    return json.dumps({"format": BACKUP_FORMAT, "version": version(), "serial": SERIAL,
                       "created": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "device_name": device_name(),
                       "settings": {k: v for k, v in read_env().items() if k.startswith("PINDI_")},
                       "ndi": read_ndi_config(), "network": read_text(NETWORK_FILE),
                       "cec_remote": read_text(CEC_REMOTE_FILE),
                       "timezone": current_timezone(), "reboot_at": reboot_time(),
                       "os_update_at": os_update_time()}, indent=2) + "\n"


def act_restore(form):
    try:
        data = json.loads(form.get("backup", ""))
        assert isinstance(data, dict) and data.get("format") == BACKUP_FORMAT
        settings, ndi, network = data["settings"], data.get("ndi", {}), data.get("network", "")
        assert isinstance(settings, dict) and isinstance(ndi, dict) and isinstance(network, str)
    except (ValueError, KeyError, AssertionError):
        return ("err", "That is not a PiNDI settings backup.")
    for k, v in settings.items():
        if not re.match(r"^PINDI_[A-Z0-9_]+$", str(k)) or not isinstance(v, str) or not valid_name(v):
            return ("err", "The backup contains an invalid setting (%s)." % k)
    if network and not network.startswith("# Written by the PiNDI web interface."):
        return ("err", "The backup contains network settings that were not written by PiNDI.")
    remote_text = data.get("cec_remote", "")  # older backups have none: the remote's buttons are cleared
    remote = read_cec_remote(remote_text) if isinstance(remote_text, str) else None
    if remote is None or check_cec_remote(remote):
        return ("err", "The backup contains invalid remote-control buttons.")
    # A backup from another unit is a template: its name and network settings would clash with that
    # unit (same IP, same NDI names), so this device keeps its own.
    other = str(data.get("serial", "")) != SERIAL
    if other:
        network = ""
        ndi = json.loads(json.dumps(ndi))  # copy
        mine = ndi_settings()["machinename"]
        sec = ndi.setdefault("ndi", {})
        if mine:
            sec["machinename"] = mine
        else:
            sec.pop("machinename", None)
    # Replace every PINDI_ setting with the backup's: those to remove come from the same verified baseline
    # write_env() starts from (not a possibly damaged file).
    with guard_lock():
        current = {k: "" for k in read_env(guard_base(ENV_FILE)) if k.startswith("PINDI_")}
        current.update(settings)
        write_env(current)
    write_ndi_config(ndi)
    write_cec_remote(remote)
    name = "" if other else str(data.get("device_name", "")).strip()
    if name and valid_name(name):
        try:
            if set_hostname(hostname_for(name)):
                later(0.3, run, "systemctl", "restart", "avahi-daemon.service")
        except RuntimeError:
            pass
    tz = str(data.get("timezone", ""))
    if tz and tz in timezones() and tz != current_timezone():
        run("timedatectl", "set-timezone", tz)
    reboot_at = str(data.get("reboot_at", ""))
    if re.match(r"^(([01]\d|2[0-3]):[0-5]\d)?$", reboot_at):
        set_reboot_time(reboot_at)
    os_update_at = str(data.get("os_update_at", ""))
    if re.match(r"^(([01]\d|2[0-3]):[0-5]\d)?$", os_update_at):
        set_os_update_time(os_update_at)
    later(0.5, restart_media)
    log("settings restored from backup of %s (%s)" % (data.get("serial", "?"), data.get("created", "?")))
    if network and network_managed() and network != read_text(NETWORK_FILE):
        NET.apply(network, "restored settings")
        return ("warn", "Settings restored. The network settings changed as well: open the device at its "
                        "(new) address within %d seconds and press Keep." % ROLLBACK_SECONDS)
    if other:
        return ("ok", "Settings from device %s applied. This device kept its own name and network settings. "
                      "Video and outgoing streams are restarting." % data.get("serial", "?"))
    return ("ok", "Settings restored. Video and outgoing streams are restarting.")


def act_reset():
    defaults = read_text(ENV_DEFAULTS)
    if not defaults:
        return ("err", "The default settings file %s is missing - run install.sh again." % ENV_DEFAULTS)
    with guard_lock():
        write_atomic(ENV_FILE, defaults)
        if not guard_save(ENV_FILE, defaults.encode("utf-8")):
            raise GuardError("The default settings were not stored correctly on the memory card (they did not read "
                             "back as written); nothing else was reset. Try again; if it keeps happening, replace "
                             "the card.")
    for path in (NDI_CONFIG, CEC_REMOTE_FILE):
        try:
            os.remove(path)
        except OSError:
            pass
    log("settings reset to defaults")
    later(0.5, restart_media)
    return ("ok", "All PiNDI settings are back to the defaults (network settings and passwords kept).")
