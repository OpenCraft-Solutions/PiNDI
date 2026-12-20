"""The Settings tab's device settings and password cards."""
import socket

from .env import read_env
from .hostname import device_name
from .ndi_config import ndi_advanced, ndi_settings, TRANSPORTS
from .schedule import os_update_time, reboot_time
from .timezone import current_timezone, timezones
from .util import esc
from .widgets import more, options


def device_settings_card(hidden):
    """Name, time zone, NDI, network buffers, schedules and the splash screen."""
    env = read_env()
    ns = ndi_settings()
    licence_fields = ""
    if ndi_advanced():
        licence_fields = (
            '<div class="row"><div><label>NDI Advanced SDK licence: vendor name</label><input type="text" '
            'name="vendor_name" value="%s" maxlength="200"></div><div><label>Vendor ID</label><input type="text" '
            'name="vendor_id" value="%s" maxlength="200"><span class="hint block">%s</span></div></div>' %
            (esc(ns["vendor_name"]), esc(ns["vendor_id"]),
             "From NDI (licensing@ndi.video). Without it the Advanced SDK is the evaluation: NDI|HX video stops "
             "after 30 minutes." if not ns["vendor_id"] else "Licensed: NDI|HX runs without a time limit."))
    return (
        '<section class="card" id="settings" data-pane="settings"><h2>Device settings</h2>'
        '<form method="post" action="/device">%s'
        '<div class="row"><div><label>Device name</label><input type="text" name="name" value="%s" maxlength="63" '
        'required><span class="hint block">In NDI source names, and the host name %s.local.</span></div>'
        '<div><label>Time zone</label><select name="timezone">%s</select></div></div>'
        '<h3 class="group">NDI</h3><div class="row">'
        '<div><label>Discovery Server (optional)</label><input type="text" name="discovery" value="%s" '
        'placeholder="e.g. 192.168.1.10" maxlength="200"><span class="hint block">Instead of mDNS. Several: comma '
        'separated.</span></div>'
        '<div><label>Receive transport</label><select name="transport">%s</select>%s</div>'
        '<div><label>Groups to receive from</label><input type="text" name="recv_groups" value="%s" '
        'placeholder="Public" maxlength="200"></div>'
        '<div><label>Groups to send to</label><input type="text" name="send_groups" value="%s" '
        'placeholder="Public" maxlength="200"></div></div>'
        '%s'
        '<label class="check"><input type="checkbox" name="net_buffers" value="1"%s> Large network buffers '
        '<span class="hint">(recommended)</span></label>%s'
        '<h3 class="group">Schedule</h3><div class="row">'
        '<div><label>Reboot every day at (optional)</label><input type="time" name="reboot_at" value="%s">'
        '<span class="hint block">Empty = never.</span>%s</div>'
        '<div><label>Install OS updates every day at (optional)</label><input type="time" name="os_update_at" '
        'value="%s"><span class="hint block">Empty = never (the default). Needs internet access.</span>%s'
        '</div></div>'
        '<h3 class="group">Splash screen</h3>'
        '<label class="check"><input type="checkbox" name="splash_info" value="1"%s> Show IP address, serial '
        'and status on it</label>'
        '<label class="check"><input type="checkbox" name="frame_timeout" value="1"%s> Show it when a '
        'connected source stops sending video for 10 s</label>%s'
        '<button>Save device settings</button></form></section>' %
        (hidden, esc(device_name()), esc(socket.gethostname()),
         options([(z, esc(z)) for z in timezones()], current_timezone()),
         esc(ns["discovery"]), options(TRANSPORTS, ns["transport"]),
         more('TCP rides out lost packets; with UDP a busy network can stall the audio for a second or more.'),
         esc(ns["recv_groups"]), esc(ns["send_groups"]), licence_fields,
         "" if env.get("PINDI_NET_BUFFERS") == "0" else " checked",
         more('Off: the system&#39;s own 208 KB, which drops video and audio packets when sending 1080p to more '
              'than one receiver.'),
         esc(reboot_time()), more('A daily reboot clears any slow build-up on installations that run for months.'),
         esc(os_update_time()), more('Security fixes for the operating system, from the internet; set it before the '
                                     'daily reboot, outside show times.'),
         "" if env.get("PINDI_SPLASH_INFO") == "0" else " checked",
         " checked" if (env.get("PINDI_FRAME_TIMEOUT_MS") or "0") not in ("", "0") else "",
         more('Off: keep the last picture, e.g. for screen captures that only send on change.')))


def password_card(hidden, user):
    return (
        '<section class="card" id="password" data-pane="settings"><h2>Password</h2>'
        '<form method="post" action="/password">%s'
        '<label>Current password</label><input type="password" name="current" autocomplete="current-password" required>'
        '<div class="row"><div><label>New password</label><input type="password" name="new" '
        'autocomplete="new-password" required></div><div><label>Repeat new password</label>'
        '<input type="password" name="confirm" autocomplete="new-password" required></div></div>'
        '<p class="hint">Changes the password of <b>%s</b>.</p>'
        '<button>Change password</button></form></section>' % (hidden, esc(user)))
