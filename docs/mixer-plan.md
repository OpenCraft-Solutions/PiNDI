# PiNDI mixer mode: plan and handoff

Status: **phase 1 (the switcher) written, not yet run on a Pi.** Branch `feature/mixer`, based on `rc/1.10.0`.

### Phase 1: done, and what is untested

- **Player** (`b916eda`): mixer mode settings; program and preview outputs with instant cuts (both received
  in full, a cut swaps them); the overlay over the program (the overlay plane, switched by `ov_mute`); the
  multiview (1920x1080 UYVY, from the low-bandwidth streams, labels, red and green tally frames); tally to the
  senders; `/run/pindi/mixer` for the web UI. Built for Bookworm amd64 and arm64 and Trixie arm64 (gcc 14)
  with the NDI SDK 6 headers, and tested with a fake NDI library and in-memory outputs (`tests/`: 24 checks,
  among them a cut in one frame without a reconnect, and the multiview rendered to a PNG). **Not run on a Pi:**
  DRM output, real NDI receivers, tally on real senders, the CPU cost.
- **Web UI** (`3f7d862`, `d351ebd`): the Mixer tab (sources, labels, overlay, each output's role), the control
  page `/mixer` (buttons, CUT, overlay, keys, follows changes made elsewhere), `POST /api/v1/mixer` and
  `mixer` in the status (API version 6), notes on the output cards. Rendered with stubbed settings and checked
  in headless Edge; the scripts pass `node --check`. **Not run on a Pi:** sign-in and CSRF through the broker,
  clicks and keys against a running player.
- **Docs:** README section "Mixer mode", `docs/agent-api.md`, `agent/pindi.conf`.
- **Since then, tested on the Pi 5:** outputs given a mixer role are switched on; cuts without the splash
  (frames made 1920x1080 UYVY, each receiver's newest frame kept); a display plane for the program's overlay;
  the overlay over the multiview's large views, with program tally for its sender. What the design below
  calls "graphics" is called "overlay" everywhere (settings `PINDI_MIXER_OVERLAY`, `_IP`; API `overlay`;
  key O).

Next: install `feature/mixer` on the Pi 5 and a Pi 3 or 4 (see "Test devices" below) and go through the
untested items above.

## Where things stand

`feature/mixer` starts from `rc/1.10.0` (agent `1.10.0-rc1`). That release candidate merges three features.
**None of them has been compiled or run on a Pi yet.** The NDI SDK headers aren't on the development
machine, so the first build happens on a device.

| Branch | What | Pushed |
| --- | --- | --- |
| `feature/cec-remote` | TV remote over HDMI-CEC: learned buttons switch sources, blank, splash (`PINDI_OUT<n>_CEC_REMOTE`, `/etc/pindi/cec-remote.v1`) | yes |
| `feature/overlay` | A second NDI stream with alpha on a DRM overlay plane over the video (`PINDI_OUT<n>_OVERLAY`, `_OVERLAY_SOURCE_IP`) | with this branch |
| `feature/auto-transport` | PiNDI-to-PiNDI: senders offer H.264 over SRT in NDI connection metadata, decoders take it or fall back to NDI (`PINDI_IN<n>_OFFER_SRT`, `PINDI_OUT<n>_VIA`, `PINDI_OUT<n>_LOW_DELAY`) | with this branch |
| `rc/1.10.0` | The three merged, `VERSION` = `1.10.0-rc1` | with this branch |

Before building on the mixer, test the RC on two Pis (see the README of each feature):

- Both C files compile.
- The CEC remote reacts.
- The overlay plane blends.
- A SpeedHQ input's decoder switches to "H.264 over SRT (from a PiNDI sender)" and falls back to NDI when the
  sender stops.
- "Lowest delay" stays on Full NDI.

Fix what fails on the RC branches first. The mixer depends on the overlay and on the low-delay path.

## The goal

A church (the motivating case) wants to drop the OBS switcher PC:

- A few HDMI cameras are captured by PiNDI encoders and sent as Full NDI (SpeedHQ, 1080p).
- ProPresenter sends lower thirds as an NDI stream with alpha.
- One person switches cameras and turns the graphics on and off.
- The program feed goes to:
  - projectors in the room with the vocalists. These need lip sync: about 2-3 frames end to end, live
    sound from a separate console.
  - about 20 TVs around the building. Delay doesn't matter there, bandwidth does.
- UniFi switches with a fiber interlink. IGMP snooping is unknown, so multicast is not yet trusted.
- The project's standard: commercial quality without commercial complexity. A layperson sets it up from
  the web UI.

## Bandwidth model (why it fits on one Pi's 1 Gbit NIC)

| Stream into the mixer | Quality | Rough load |
| --- | --- | --- |
| Program source | Full NDI | 100-150 Mbit/s |
| Preview source, kept connected | Full NDI | 100-150 Mbit/s |
| Graphics (ProPresenter, alpha) | Full NDI | about 100 Mbit/s, less for still graphics |
| Every multiview tile | the sender's NDI low-bandwidth stream (about 640x360) | a few Mbit/s each |

About 300-450 Mbit/s comes in. Outbound is the problem: 20 TVs pulling Full NDI would need about 2.5
Gbit/s. The program feed to the TVs must use H.264 over SRT (8 receivers per sender), multicast, or a repeater
Pi (phase 3).

Hardware: a Pi 5 has the CPU for 2-3 full 1080p SpeedHQ decodes plus about 16 tiles, but **no H.264
encoder**. A Pi 4 has the encoder but likely not the CPU for all of that. The likely answer is a Pi 5 mixer
whose Full NDI program feed goes to a Pi 4 that re-sends it as H.264. Measure before promising anything.

## Design

### Settings (`/etc/default/pindi`, all new)

| Key | Meaning |
| --- | --- |
| `PINDI_MIXER=1` | Mixer mode on (device-wide). Off by default. |
| `PINDI_MIXER_SRC<k>`, `PINDI_MIXER_SRC<k>_IP` | Source k = 1..8: NDI stream name (matched like an output's stream, `name_matches`) and optional sender IP |
| `PINDI_MIXER_PROGRAM=1` | The output that shows program at full quality. Its `PINDI_OUT<n>_OVERLAY` is the graphics. |
| `PINDI_MIXER_MULTIVIEW=2` | The output that shows the multiview. 0 = none. Default: 2 if the Pi has a second HDMI port. |

In mixer mode both outputs ignore their own stream settings. Standby (`standby_min`) is off for them.

### Live control: `/run/pindi-ctl/mixer` (web UI to player)

```
program=<k>        1-based source number
preview=<k>
graphics=<0|1>     the program output's overlay shown or hidden
```

The web UI implements a cut (swap program and preview) and writes the result. The player only applies
state. The player's program thread `stat()`s the file on every loop pass (about every 15 ms) and compares
the mtime, as `switch_poll` does for `out<n>.source`. The player writes the state it reached to
`/run/pindi/mixer` (program, preview, graphics, each source's state) for the web UI and API.

### Player (`agent/pindi-player.c`)

Both mixer outputs get their own thread functions instead of `receiver()`. Start them in `start_receivers()`
when `mix.on`. The overlay thread `ov_thread` stays as it is: it already runs for any output with
`OVERLAY` set.

**`mixer_program(o)`, the program output:**

- Two NDI receivers:
  - `pg`, the program: captured with `post_frame(o, &v, recv_us)` and `audio_play`/`share_audio`.
  - `pv`, the preview: full quality, color format as `receiver()` chooses it. It is captured with a
    0 ms timeout and freed at once, so its queue never holds stale frames.
- Each receiver uses `recv_create_v3`. Find the sources with one `find_create_v2` instance, as `receiver()`
  does, including `PINDI_EXTRA_IPS`. Publish the source list with `sources_publish` when `sources_owner(o)`.
- **Cut:** if the new program is the source the `pv` receiver holds, swap `pg` and `pv`. The next captured
  frame is the new program, with no reconnect. SpeedHQ is intra-only, so a warm receiver needs no keyframe.
  Call `audio_close(o)` on a swap, because the format may differ.
- Program equal to preview: one receiver only.
- **Graphics toggle:** add `bool ov_mute` to `struct output` (atomic). AND it into the two places that decide
  whether the overlay shows: `ov_pick()` (`show = show && o->ov_on && ...`, about line 1193 on this branch)
  and the overlay-only commit in `output_service()` (`bool want = !o->on_splash && o->ov_on && ...`, about
  line 2104). Then `wake()` the main thread so an overlay-only commit takes it off or puts it back.
- Lost source: no frames for 3 s and no connections, or no such source found. Set the status ("searching",
  "waiting for <name>") and call `request_splash(o)`. A lost preview only shows in the state file.
- Force the low-delay path: no NDI|HX hardware decoder switching (`hwdec_*`), no PiNDI SRT offer. Treat the
  program output as `low_delay` (Full NDI, fast pacing). Sources are expected to be Full NDI (SpeedHQ). An
  NDI|HX source still works through the SDK's software decoding, slowly.
- When `o->usable` is false (display unplugged): destroy both receivers, keep discovering, poll slowly.

**`mixer_multiview(o)`, the multiview output:**

- One receiver per configured source, `bandwidth = NDIlib_recv_bandwidth_lowest`, color UYVY_BGRA, no audio.
  Poll all of them with a 0 ms timeout in a loop.
- A UYVY canvas of 1920x1080. Hand it to the display with `post_frame()` as a synthetic
  `NDIlib_video_frame_v2_t` (UYVY, stride 3840) at about 30 fps. The plane scales it to the display,
  so the rest of the output path is unchanged.
- Layout:
  - PREVIEW (left) and PROGRAM (right): 960x540 each, top half.
  - 8 source tiles: 480x270 each, two rows of 4, bottom half.
- Each new low-bandwidth frame of source k is scaled straight into its tile, and into the large view if k is
  preview or program. Use nearest neighbour on UYVY macropixels (even source x), with a precomputed x map per
  source size and tile size. Then free the frame.
- On each tick, draw over the tiles:
  - Borders: 4 px, red for program, green for preview, dark grey otherwise. In BT.709 video-range YUV,
    red is about Y 63 / U 102 / V 240 and green about Y 173 / U 42 / V 26.
  - Label bars at the bottom of each tile (32 px darkened) with the source name, and "PREVIEW" / "PROGRAM"
    on the large views.
  - "no signal" on a tile with nothing.
- Text: the FreeType `face` in the player is **main-thread only** (`draw_text` draws to XRGB). The
  multiview thread opens its own `FT_Library`/`FT_Face` (same font, `PINDI_FONT`). It renders each label once
  to an 8-bit alpha mask when the name changes, and blends the masks into UYVY: Y toward 235 by alpha, U/V
  toward 128 by the pair's mean alpha.
- Cost estimate: 8 tiles plus 2 large views at 30 fps comes to about 60 Mpixel/s of scaling, plus the
  `post_frame` copy (about 120 MB/s). Measure on a Pi 4 and a Pi 5.

### Web UI (`agent/pindi-web.py`)

- **A Mixer card in settings:**
  - mixer mode on/off
  - 8 source rows: stream name with a datalist of `visible_sources()`, and source IP
  - program output and multiview output
  - Saving restarts the player.
  - Validate like an output's stream (`check_stream`): NDI names only, no `rtp://` or `srt://` in phase 1.
- **A control page `/mixer`** for a tablet:
  - a PREVIEW row and a PROGRAM row of big buttons, one per source
  - CUT
  - GRAPHICS on/off
  - live tally from `/run/pindi/mixer`, polled like `/api/status` (or a faster `/api/mixer`)
  - keyboard: 1-8 for preview, Space or Enter to cut, G for graphics
- POSTs go to the root broker (it writes `CTL_DIR`, as `write_switch` does). Keep the round trip short:
  no player restart, no `write_env`.
- **API:** `POST /api/v1/mixer` `{"preview": k, "program": k, "cut": true, "graphics": bool}`, and the state
  under `"mixer"` in `/api/v1/status`. Raise `API_VERSION` and document it in `docs/agent-api.md`. This lets
  Bitfocus Companion or a Stream Deck drive it over plain HTTP.
- Back up, restore and reset include the new keys, as they do the other settings.

### Phases

1. **Switcher:**
   - mixer mode settings
   - program output with warm preview and instant cuts
   - graphics toggle
   - multiview
   - control page
   - API
2. **Program out as a stream ("virtual output"):**
   - Composite program and graphics in memory: a CPU alpha blend of BGRA over UYVY at 1080p30, about a
     core on a Pi 5.
   - Send it as NDI (`send_create`, SpeedHQ by the SDK).
   - On a Pi 4, alternatively H.264 through `pindi-sender`'s encoder path. Reuse `hwenc_*` and `srt_out`:
     consider moving them to a shared file.
   - With this, the TVs and projectors receive the program like any other PiNDI stream.
3. **Distribution:**
   - Multicast in the automatic transport choice: senders also offer an RTP multicast group in the same
     connection metadata, and decoders prefer it when IGMP works.
   - A repeater mode: a Pi 4 takes the mixer's Full NDI program and re-sends H.264 over SRT or multicast.
4. **Later:**
   - Dissolve and fade transitions: blend two full frames. The CPU cost is the question.
   - A hardware control surface over USB (Stream Deck directly).
   - Audio follow-video, or a fixed audio source.
   - More sources than 8.

## Conventions for whoever continues

- **Commits:** no Claude or Co-Authored-By attribution lines in commits or PRs. Look at the subjects in
  `git log` ("Agent 1.10.0: ...") and the explanatory bodies, which say what's untested.
- **Branches:** one feature per branch. Merge features into an RC branch (`rc/<version>`) for device tests.
  Version bumps go in `agent/VERSION`. Whichever feature merges second takes the next minor.
- **Code style:** C comments describe behaviour in plain words. Settings get a line in `agent/pindi.conf`
  and a README section. Every web setting has validation and survives backup and restore.
- **Test devices:** on 192.168.42.x: PiNDI-Kitchen (.140) and PiNDI-3B-2 (.141), both Pi 3B, and PiNDI-5-1 (.153),
  a Pi 5. The Pi 4 at .146 was not on the network in December 2026. They answer HTTPS with a `Server: PiNDI`
  header. Deploy a branch with scp plus `install.sh`. The login is `pindi`/`pindi`.
- **Python helpers:** Python isn't installed on the Windows host, and WSL's only distro may be Docker Desktop's
  (no Python). Use a container: `docker run --rm -v <repo>:/src:ro python:3.12-slim python -I ...`. The web UI
  can be rendered with stubbed `read_env()`, `outputs()` and `inputs()` for checks without a Pi.
- **Splitting large files:** `pindi-player.c` (about 7.5k lines) and `pindi-web.py` are due to be split, on
  their own refactor branch after these features merge. The mixer threads are a natural first file of their
  own (`mixer.c`), if the build in `install.sh` is extended to more than one translation unit.

## Answers to the open questions (December 2026)

- Control surface: a physical Stream Deck is wanted, but later. The web page and the API come first (Companion
  can drive the API).
- 8 sources is enough for now.
- Each output's role is a setting: program, preview or multiview (more roles may come). Done that way.
- Cuts only in phase 1.

## Open questions for the user (as first asked)

- Control surface: the web UI on a tablet plus HTTP API is the assumption. Is a physical Stream Deck wanted in
  phase 1?
- Is 8 sources enough?
- Should the multiview have its own HDMI port (Pi 4/5 have two), or share one screen with program?
- Cuts only in phase 1: is a dissolve needed on day one?
