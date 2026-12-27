"""Restarting the media services after a settings change."""
from .recording import restart_recorder
from .util import run


def restart_sender():
    run("systemctl", "restart", "pindi-sender.service")
    restart_recorder()  # the input's name (in the file names) or whether it is captured may have changed


def restart_media():
    run("systemctl", "restart", "pindi.service", "pindi-sender.service")
    restart_recorder()
