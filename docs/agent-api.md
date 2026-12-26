# PiNDI agent HTTP API

The API every PiNDI device serves, and that the endpoint manager is built against. Implemented in
`agent/web/` (`api_status` and `api_post` in `api.py`, the `/api/v1/` routes in `handler.py`).

## Basics

- **HTTPS only**, port 443. A request carrying the valid token over plain HTTP gets a 403 and the token is
  replaced at once, because it crossed the network unencrypted.
- **Certificates** are self-signed unless one was uploaded. Pin the device's certificate or public key; don't
  just switch checks off. The manager pins the certificate's SHA-256 fingerprint. A device makes a new
  self-signed certificate only when it gets a host name or address its current one doesn't cover (not at
  every boot), and keeps its key, so a client that pins the public key keeps trusting it.
- **Authentication:** `Authorization: Bearer <token>` or `X-API-Key: <token>`. Tokens in the URL aren't
  accepted. Wrong tokens are answered after a second and never lock anyone out.
- **Bodies** are JSON or form data (except the update package, below). Answers are JSON.
- **Versioning:** everything is under `/api/v1/` and nothing is removed. `api_version` in the status
  rises when something is added. It is missing (treat it as 1) before agent 1.3.0.

| `api_version` | Agent | Added |
| --- | --- | --- |
| 1 | ≤ 1.2 | status, output source, identify, restart |
| 2 | 1.3.0 | `api_version`, `device.metrics`, `device.update`; reboot, update, update log, thumbnails, token from a sign-in |
| 3 | 1.4.0 | shutdown |
| 4 | 1.7.0 | H.264 RTP and SRT: `rtp://` and `srt://` output streams, the inputs' `codec`, `rtp_dest` and `srt_url`, their SDP files |
| 5 | 2.0.0 | each output's `overlay` |
| 6 | 2.0.0 | the mixer: `mixer` in the status, `POST /api/v1/mixer` |
| 7 | 2.0.0 | device settings (`GET`/`POST /api/v1/settings`), a web session (`POST /api/v1/session`) |
| 8 | 2.0.0 | screens on and off (`POST /api/v1/display`), each output's `display.power` |

## Requests

### `POST /api/v1/token` (no token: a sign-in)

```json
{"user": "pindi", "password": "pindi"}
```

→ `200 {"token": "..."}` for a member of the device's `sudo` group. `401` for a wrong login, `429` while that user
or address is locked out (the same lockouts as the sign-in page: 5 failures per user and address, 30 per address,
in 10 minutes). The token is the device's single API token, the same one shown in Device settings.

### `GET /api/v1/status`

```jsonc
{
 "api_version": 8,
 "device": {
  "name": "Lobby left", "ndi_name": "LOBBY-LEFT", "serial": "10000000abcd1234", "model": "Raspberry Pi 4 Model B",
  "version": "1.3.0", "ip": "192.168.1.50",
  "health": "CPU 52 °C · load 0.8 (4 cores) · memory 31% used · storage 40% used · up 3 d 2 h",
  "power": "OK",                       // or the under-voltage / throttling warning text
  "network": "41.2 Mbit/s in, 0.3 Mbit/s out (1000 Mbit/s link)",
  "metrics": {                         // numbers for graphs; null where unknown
   "cpu_temp": 52.1, "load": 0.81, "cores": 4, "memory_pct": 31.0, "storage_pct": 40.2, "uptime": 266400,
   "throttled": 0,                     // vcgencmd get_throttled bits
   "rx_bps": 41200000, "tx_bps": 300000, "link_mbps": 1000
  },
  "update": ""                         // software update: "running", "failed", "done" (rebooting) or ""
 },
 "outputs": [{
  "n": 1, "connector": "HDMI-A-1", "enabled": true,
  "state": "playing",                  // or "waiting for <stream>", "player not running", ...
  "target": "CAM 2",                   // the stream it shows (OUT_<serial>[_n] by default)
  "stream": "CAM 2",                   // the setting: "" = the default (an SRT stream without its passphrase)
  "source_ip": "192.168.1.21",         // "" = any sender
  "backup": "", "source": "STUDIO-A (CAM 2)", "video": "1920x1080 59.94p", "format": "Full NDI (SpeedHQ)",
  "audio": "48 kHz stereo", "latency": "2 frames",
  "display": {"link": "connected", "mode": "1920x1080@60",
              "power": "on"},       // "off": turned off with POST /api/v1/display (API version 8; absent before)
  "overlay": {                         // graphics with alpha over the video (API version 5; absent before)
   "stream": "GFX", "source_ip": "",   // the setting: "" = no overlay
   "state": "receiving",               // "searching", "connecting", "receiving", "not shown: no transparency
                                       // (alpha) in this stream", "off: ...", or "" without an overlay
   "source": "CASPAR (GFX)", "video": "1920x1080 30.00 fps"
  }
 }],
 "inputs": [{
  "slot": 1, "device": "/dev/v4l/by-id/...", "present": true, "enabled": true, "name": "IN_10000000abcd1234",
  "state": "ON AIR", "mode": "MJPG 1920x1080@30", "fps": "30.0", "audio": "48 kHz stereo", "on_air": true,
  "codec": "speedhq",                  // "speedhq" (Full NDI), "hx" (NDI|HX), "rtp" (H.264 RTP) or "srt" (H.264
                                       // SRT; API version 4)
  "rtp_dest": "",                      // codec "rtp": where it is sent, "239.255.0.1:5004" (multicast or unicast)
  "srt_url": ""                        // codec "srt": "srt://:9000" (it listens: receivers call it there) or
                                       // "srt://192.168.1.60:9000" (it calls that receiver); never with the
                                       // passphrase: "srt://:9000 (encrypted)" instead
 }],
 "sources": [                          // every NDI source this device sees
  {"name": "STUDIO-A (CAM 2)", "stream": "CAM 2", "ip": "192.168.1.21"}
 ],
 "recording": {                        // recording to a USB drive (agent 1.8.0; absent before)
  "enabled": true,                     // the setting: record when a drive is plugged in
  "available": true,                   // false on a Pi 5 (no H.264 encoder)
  "state": "ready",                    // or "off", "no USB drive: plug one in to record", "the drive is full:
                                       // recording stopped", ...
  "drive": {                           // null without a drive
   "model": "SanDisk Cruzer Dial", "label": "ESD-USB", "filesystem": "vfat",  // vfat, exfat, ntfs, ext4
   "size": 31993102336, "free": 26407665664
  },
  "inputs": [{
   "slot": 1, "name": "CAMERA_2", "record": true,  // record: the input's setting
   "state": "recording (00:12:31) · 2026-11-08_09-30-00_CAMERA_2.ts · 912 MB · 9.8 Mbit/s",
                                       // or "waiting for the input", "no signal", "not recorded", ...
   "file": "2026-11-08_09-30-00_CAMERA_2.ts",  // the file being written ("" when not recording)
   "bytes": 912000000, "seconds": 751
  }]
 },
 "mixer": {                            // mixer mode (API version 6; absent before)
  "on": true,                          // mixer mode on, with at least one source and one output role
  "program": 2, "preview": 4,          // source numbers (1-10)
  "overlay": false,                    // the overlay stream shown over the program
  "overlay_stream": "GFX",             // the setting: "" = none
  "blank": false,                      // BLANK: the program black and silent (the overlay off with it)
  "freeze": false,                     // FREEZE: the program picture held (the sound goes on)
  "behind": false,                     // the Pi can't keep up: preview and multiview slowed down
  "ndi": {"program": 1, "multiview": 0},  // the NDI outputs switched on, with how many receive each
                                       // (null: not started yet)
  "sources": [{                        // the set-up sources only
   "source": 2, "stream": "CAM 2", "source_ip": "", "label": "Pulpit",  // label: the stream name if none set
   "state": "live",                    // "live", "no video", "connecting", "on the network", "not found",
                                       // "starting" or "player not running"
   "video": "1920x1080 59.94p"
  }],
  "outputs": {"1": "program", "2": "multiview"},  // the outputs with a role: program, preview or multiview
  "player": true                       // false: the player isn't running (program and preview: as last asked)
 }
}
```

Cheap enough to poll every few seconds. It only reads status files and doesn't enumerate devices.

### `POST /api/v1/outputs/<n>/source`

```json
{"stream": "CAM 2", "source_ip": "192.168.1.21", "backup": ""}
```

Any subset. The output switches live and the setting is saved. A stream is matched by the part of the NDI
name in brackets, case-insensitively. With `source_ip`, only from that sender. `"stream": ""` is the default
stream, `OUT_<serial>[_n]`. → `200 {"ok": true, "output": 1, "stream": "CAM 2", "source_ip": "...", "backup": ""}`,
`404` for an unknown output, `400` for an invalid name or address.

An H.264 RTP stream instead of NDI (API version 4): `"stream": "rtp://239.255.0.1:5004"` joins that multicast
group, `"rtp://:5004"` receives what is sent to the device's own address on that port (ports 1024-65532; the
next three carry RTCP and audio). `source_ip` then accepts packets from that sender only. The backup must be
an NDI stream.

An SRT stream (API version 4): `"stream": "srt://192.168.1.21:9000"` calls that sender (a PiNDI input whose
`srt_url` is `srt://:9000`, OBS, an encoder...), `"srt://:9000"` waits for a sender to call the device
(`source_ip` then accepts that sender only). Add `?passphrase=...&latency=<ms>` as for ffmpeg and VLC; spaces,
dollar signs, quotes, backslashes and backticks are written %-encoded (`400` otherwise). At most 159 characters.
The status shows the stream without its passphrase.

### `GET /api/v1/inputs/<n>/stream.sdp`

The session description of input *n* when it is sent as H.264 RTP (API version 4), as `application/sdp`: open
it in VLC, ffmpeg (`-protocol_whitelist file,udp,rtp -i stream.sdp`) or OBS to receive the stream. It is
written with the first keyframe, so `404` until the input is sending.

### `GET /api/v1/outputs/<n>/thumb.jpg`

Output *n*'s current picture as JPEG. Asking for it keeps the player rendering thumbnails for 15 s, so the first
request after a while may get a `404`.

### `POST /api/v1/mixer`

Changes what the mixer shows (API version 6). Any of:

```json
{"preview": 3, "program": 1, "cut": true, "auto": false, "overlay": "toggle", "blank": "toggle", "freeze": "toggle"}
```

They are applied in that order. `preview` and `program` are source numbers. `cut` swaps program and preview
(instant: both are received in full all the time). `auto` swaps them too, with a crossfade (its length is set
on the Mixer tab, 1 s by default; a cut while the program is BLANK). `overlay` and `blank` are `true`, `false` or
`"toggle"`; `blank` makes the program black and silent, and switches the overlay off while it lasts. `freeze`
(also `true`, `false` or `"toggle"`) holds the program picture while the sound goes on; a cut, `auto`, a new
program or `blank` ends it. So
`{"preview": 3, "cut": true}` puts source 3 on air at once.
→ `200 {"ok": true, "program": 3, "preview": 1, "overlay": false, "blank": false, "freeze": false}`: what was asked for. The player applies it
within a few milliseconds, and the status then shows it. `400` for a source that isn't set up, or a value that
isn't true or false. `409` while mixer mode is off. The sources, labels and the outputs' roles are set up in the
web interface only.

### `GET /api/v1/settings`

The Device settings form's values (API version 7; the NDI licence, which is per device, is left out):

```json
{"name": "Lobby", "timezone": "Europe/Berlin", "discovery": "", "recv_groups": "", "send_groups": "",
 "transport": "tcp", "net_buffers": true, "reboot_at": "04:30", "os_update_at": "", "splash_info": true,
 "frame_timeout": false}
```

`transport` is `tcp` or `udp`; `reboot_at` and `os_update_at` are `HH:MM` or `""` (never). Several servers or
groups are comma separated.

### `POST /api/v1/settings`

Any subset of the keys above; the rest stay as they are. The values are checked as the form checks them, and
the video restarts only when something it uses changed (the name, NDI settings, network buffers, splash).
→ `200 {"ok": true, "message": "Device settings saved.", "settings": {...}}`, `400 {"error": "..."}` for a wrong
value or an unknown key. The endpoint manager changes several devices at once this way.

### `POST /api/v1/session`

A session for the device's web interface, signed in as its first administrator (API version 7):
→ `200 {"session": "...", "user": "pindi"}`. Send it as the cookie `pindi_session`. The endpoint manager opens the
device's pages through itself this way, so nobody signs in to each device: it sends `X-Forwarded-Prefix: /d/<id>`,
and the pages' links (relative, under `<base href>`) follow that path. The token allows as much as a sign-in
already (updates, reboots, every setting): keep it as secret as the administrator's password.

### `POST /api/v1/identify`

`{"output": 1}`, or 0 for all outputs. The device name, IP and serial show on the screen for 15 s.

### `POST /api/v1/display`

Turns screens off or on (API version 8): `{"output": 1, "on": false}`, or `"output": 0` for every output.
Off sends the TV HDMI-CEC Standby and switches the HDMI signal off, so a monitor without HDMI-CEC sleeps too; the
screen then stays off, whatever arrives, until it is turned on. On brings the signal back and sends the TV Image
View On and Active Source, so it wakes and changes to this device's input. An output the mixer uses keeps its
signal (HDMI-CEC only). The request lasts until the next boot. → `200 {"ok": true, "outputs": [1], "on": false,
"confirmed": true}`: `confirmed` is false when the player hadn't carried it out within 2 s (not running, say).
Each output's `display.power` in the status says which it is.

### `POST /api/v1/restart`

Restarts the video and outgoing streams (`pindi` and `pindi-sender` services).

### `POST /api/v1/reboot`

Reboots the device about a second after answering `200 {"ok": true}`.

### `POST /api/v1/shutdown`

Shuts the device down about a second after answering `200 {"ok": true}` (API version 3). Nothing on the
network can start it again: it stays off until its power is unplugged and plugged back in.

### `POST /api/v1/update`

The body is a signed update package from `agent/make-update.sh`, as `application/octet-stream`, at most 32 MB.
`?downgrade=1` allows an older version than the installed one. The device checks the signature against
the `update-key.pub` it was installed with, then installs in the background and reboots.
→ `200 {"ok": true, "message": "Installing PiNDI 1.3.1. ..."}`, `400 {"ok": false, "message": "Update refused: ..."}`,
`409` while an update is already running.

### `GET /api/v1/update`

`{"state": "running" | "failed" | "done" | "", "log": "<last 20 000 characters>"}`. The state is `""` when no
update has run since the last boot.
