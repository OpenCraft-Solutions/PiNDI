# The web interface

PiNDI's web administration: the pages, the HTTP API and every change to the
device's settings. It uses only Python's standard library. `pindi-web.py`
(next to this folder) starts it in one of four ways:

| Command | Service | Runs as |
| --- | --- | --- |
| `pindi-web.py` | `pindi-web`: the front end (HTTPS, pages, uploads) | the `pindi-web` user |
| `pindi-web.py --broker` | `pindi-webd`: sign-in, sessions, and every change | root, no network |
| `pindi-web.py --guard check\|save\|restore` | `pindi-guard` and `install.sh`: the configuration guard | root |
| `pindi-web.py --netlog` | `pindi-netlog`: the network log | the `pindi-web` user |

`install.sh` copies this folder to `/usr/local/lib/pindi/web-<hash>/web/`,
named after its contents, and then writes the folder's name into the
installed `pindi-web.py`. An update or a power cut therefore never leaves old
and new modules mixed. The previous version's folder is kept until the next
installation.

Each module does one job. A module imports what it uses from the modules
listed above it here (`from .x import name`), and never from below:

| Area | Modules |
| --- | --- |
| Basics | `config` (paths, ports), `util` (logging, commands, atomic writes, escaping), `widgets` (form parts), `pam` |
| Settings files | `guard_store`, `guard` (the configuration guard), `env` (`/etc/default/pindi`), `boot_config` (`config.txt`), `timezone` |
| Network | `network` (wired, with rollback), `wifi`, `act_wifi`, `traffic`, `clock` |
| Device | `output_settings`, `encoders`, `choices` (form choices), `health`, `ndi_config`, `tls`, `schedule`, `hostname` |
| Outputs and inputs | `tally` (tally's fields and checks), `overlay`, `capture`, `csi` (HDMI bridges), `inputs`, `streams` (SRT and RTP addresses, ports), `outputs` |
| Mixer, remote, recording | `mixer`, `mixer_apply`, `cec`, `dbus_lite`, `bt_hid`, `bt_remote` (the Bluetooth remote), `remote_source` (where an input's TV remote buttons go), `recording`, `services` (restarts), `switches` (live changes) |
| Sign-in | `sessions`, `lockout` |
| Pages | `pages` (the frame, sign-in), `mixer_page`, `remote_page` (the phone remote), `mixer_remote` (the mixer's phone console), the dashboard's cards (`card_overview`, `output_extras`, `card_output`, `input_stream_fields`, `input_capture_fields`, `card_input`, `card_outgoing`, `card_recording`, `card_settings`, `card_network`, `card_system`) and `dashboard` |
| Forms (`act_*`) | `act_output`, `act_mixer`, `act_outgoing`, `act_tally`, `password`, `device`, `backup`, `update`, `logs`, `api` (and the `act_*` in `network`, `csi`, `cec`, `recording`) |
| The network log | `netlog_text`, `netlog` |
| Processes | `broker_client`, `broker_ops` (what the broker does), `broker`, `static` (`static/`: style sheet, scripts, icon), `handler` (HTTP), `server`, `main` |

The front end can read the device's state but can't change it. Every form
goes to the broker (`broker_ops.ACTIONS`), which checks the session and its
CSRF token first. A form handler (`act_*`) returns `("ok" | "err", message)`:
the message the page shows next. A handler that checks many values does it in
helpers that raise `util.FormError` (see `act_output`).

## Checking a change

`tests/run.sh` (Docker) checks this package with pyflakes. It then runs
`tests/web`, which starts the broker and the front end on a fake device,
signs in, opens every page and sends every form.

To try it on a PC, run `python3 pindi-web.py --broker` as root and
`PINDI_WEB_PORT=8443 python3 pindi-web.py`. Do this in a container or a
throwaway VM, not on your own machine: the broker writes system files.
