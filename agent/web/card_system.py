"""The System tab: maintenance (identify, restart, logs, updates, backups) and the HTTP API."""
import os
import time

from .config import ENV_FILE
from .guard_store import guard_history
from .health import version
from .pages import certificate_html
from .util import esc
from .widgets import more


def system_card(hidden):
    """Buttons, logs and downloads, software updates, restoring and resetting the settings."""
    restores = []  # what the configuration guard put back in the last 7 days (newest first)
    for line in guard_history():
        f = line.split("\t")
        try:
            if len(f) == 4 and time.time() - time.mktime(time.strptime(f[0], "%Y-%m-%d %H:%M:%S")) < 7 * 86400:
                restores.append(f)
        except ValueError:
            pass
    guard_note = ""
    if restores:
        guard_note = ('<p class="msg warn">The configuration was damaged or changed outside PiNDI and was put back '
                      'from its verified copy:<br>%s<br>If this happens again, replace the memory card.</p>' %
                      "<br>".join(esc("%s: %s (%s)%s" % ("PiNDI settings" if p == ENV_FILE else os.path.basename(p), w,
                                                         t, "" if r == "restored" else " - putting it back failed"))
                                  for t, p, w, r in restores[:5]))
    return (
        '<section class="card" id="system" data-pane="system"><h2>System</h2>%s'
        '<div class="buttons"><form class="inline" method="post" action="identify">%s'
        '<input type="hidden" name="n" value="0"><button class="secondary">Identify all screens</button></form>'
        '<form class="inline" method="post" action="restart">%s'
        '<button class="secondary">Restart video</button></form>'
        '<form class="inline" method="post" action="reboot" data-confirm="Reboot the device now?">%s'
        '<button class="danger">Reboot</button></form></div>'
        '<div class="buttons"><a class="button secondary" href="logs">View logs</a>'
        '<a class="button secondary" href="diagnostics">Download diagnostics</a>'
        '<a class="button secondary" href="backup">Download settings backup</a></div>'
        '<details class="cfg" id="sys-update"><summary>Software update (PiNDI %s)</summary>'
        '<form method="post" action="update" id="update-form" data-confirm="Install this update? Video '
        'stops and the device reboots when it is done.">%s'
        '<input type="file" id="update-file" accept=".tar.gz,.tgz,application/gzip">'
        '<input type="hidden" name="package" id="update-data"><label class="check"><input type="checkbox" '
        'name="downgrade" value="1"> Allow an older version</label><p class="hint">Settings are kept.</p>%s'
        '<button class="secondary" id="update-button" disabled>Install update</button> '
        '<a href="update">Last update log</a></form>'
        '<div class="buttons"><form class="inline" method="post" action="os-update" data-confirm="Download and '
        'install operating-system updates now? Video keeps running; it needs internet access.">%s'
        '<button class="secondary">Install OS updates now</button></form>'
        '<a class="button secondary" href="os-update">OS update log</a></div></details>'
        '<details class="cfg" id="sys-restore"><summary>Restore or reset settings</summary>'
        '<form method="post" action="restore" id="restore-form">%s<label>Restore settings from a backup file'
        '</label><input type="file" id="restore-file" accept=".json,application/json">'
        '<input type="hidden" name="backup" id="restore-data">%s'
        '<button class="secondary" id="restore-button" disabled>Restore</button></form>'
        '<form method="post" action="reset" data-confirm="Reset all PiNDI settings (outputs, '
        'outgoing streams, device and NDI settings) to the defaults? Network settings and passwords are kept.">'
        '%s<button class="danger">Reset settings to the defaults</button></form></details></section>' %
        (guard_note, hidden, hidden, hidden, esc(version()), hidden,
         more('An update package is made and signed with <code>make-update.sh</code>; packages without a valid '
              'signature are refused.'), hidden, hidden,
         more('Restores outputs, outgoing streams, device and NDI settings. Network settings are restored too, with '
              'the usual automatic rollback. A backup from another device is used as a template: this device keeps '
              'its own name and network settings. A backup contains the NDI licence (vendor ID) if one is set: keep '
              'it private. Wi-Fi passwords and the API token are not in it.'), hidden))


def api_card(hidden, secrets):
    """The API token and its commands, then the HTTPS certificate's card."""
    api = (
        '<details class="card" id="api" data-pane="system"><summary><h2>HTTP API</h2></summary>'
        '<p class="hint">For control systems '
        '(e.g. Bitfocus Companion, Crestron) and scripts. Send the token as <code>Authorization: Bearer '
        '&lt;token&gt;</code>.</p>'
        '<dl><dt>Token</dt><dd><code>%s</code>%s</dd></dl>'
        '<details class="more"><summary>Commands</summary><dl><dt>Status</dt><dd><code>GET /api/v1/status</code>'
        '</dd><dt>Switch</dt><dd><code>POST /api/v1/outputs/1/source</code> with <code>{"stream": "CAM 2", '
        '"source_ip": ""}</code></dd><dt>Identify</dt><dd><code>POST /api/v1/identify</code> with '
        '<code>{"output": 1}</code> (0 = all)</dd><dt>Screens on/off</dt><dd><code>POST /api/v1/display</code> '
        'with <code>{"output": 0, "on": false}</code> (0 = all)</dd><dt>Restart</dt><dd><code>POST /api/v1/restart</code></dd>'
        '<dt>Shut down</dt><dd><code>POST /api/v1/shutdown</code> (it stays off until its power is cycled)</dd>'
        '<dt>Settings</dt><dd><code>GET /api/v1/settings</code>, <code>POST /api/v1/settings</code> with '
        '<code>{"reboot_at": "04:30"}</code></dd>'
        '</dl></details><form method="post" action="api-token" data-confirm="Generate a new API token? The current '
        'one stops working.">%s<button class="secondary">New token</button></form></details>' %
        (esc(secrets["api_token"]),
         '<span class="hint block warn">%s</span>' % esc(secrets["token_note"])
         if secrets["token_note"] else "", hidden))
    cert = certificate_html(hidden)
    if cert:
        api += '<details class="card" id="tls" data-pane="system">%s</details>' % cert
    return api
