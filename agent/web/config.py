"""Paths, ports and limits shared by the web interface's parts."""
import os
import re


PORT = int(os.environ.get("PINDI_WEB_PORT", "443"))  # HTTPS


HTTP_PORT = int(os.environ.get("PINDI_WEB_HTTP_PORT", "80"))  # only redirects to HTTPS


TLS_DIR = "/etc/pindi/tls"


MAX_CONNECTIONS = 64  # at once; more are closed straight away


MAX_PER_ADDRESS = 8  # from one address: one misbehaving client can't lock everyone else out


REQUEST_TIMEOUT = 20  # seconds a connection may sit idle (TLS handshake, headers, body)


BODY_MAX = 65536


ENV_FILE = "/etc/default/pindi"


ENV_DEFAULTS = "/usr/share/pindi/pindi.conf"


VERSION_FILE = "/usr/share/pindi/version"


NDI_CONFIG = "/etc/pindi/ndi-config.v1.json"  # NDI_CONFIG_DIR=/etc/pindi in the player/sender units


NETWORK_FILE = "/etc/systemd/network/20-pindi-wired.network"


RUN_DIR = "/run/pindi"  # written by the player and sender (pindi-media): read here, never written by root


CTL_DIR = "/run/pindi-ctl"  # root-only (the broker): live switches and Identify for the player


WEB_RUN = "/run/pindi-web"  # the web front end's own: preview requests for the player


BROKER_DIR = "/run/pindi-webd"


BROKER_SOCK = BROKER_DIR + "/broker.sock"


WEB_USER = "pindi-web"  # the network-facing front end runs as this user


ADMIN_GROUP = "sudo"


MEDIA_GROUP = "pindi-media"  # pindi-player and pindi-sender run as this user


SESSION_TTL = 8 * 3600


ROLLBACK_SECONDS = 120


ENV_LINE = re.compile(r"^([A-Z_][A-Z0-9_]*)=(.*)$")


# The boot partition: recognised by its mount, not by config.txt (which the configuration guard may have to put
# back when it is missing).
BOOT_DIR = ("/boot/firmware" if os.path.ismount("/boot/firmware") or os.path.exists("/boot/firmware/config.txt")
            else "/boot")


CONFIG_TXT = BOOT_DIR + "/config.txt"


CMDLINE_TXT = BOOT_DIR + "/cmdline.txt"
