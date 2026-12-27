# pindi-player

The splash screen, the receivers and the mixer: one program, built from the
files in this folder. `install.sh` builds and installs it on the device
(`/usr/local/bin/pindi-player`, run by `pindi.service`). To build it while
working on it, run `make` here (NDI headers in `/usr/local/include/ndi`, or
`make NDI=<dir>`). `tests/run.sh` builds it and runs the mixer test without a
Pi.

Each file does one job. `x.c` keeps everything private (`static`) unless
another file uses it, and `x.h` declares what other files can use. Every
header includes `common.h` first: logging, settings, the clock and the NDI
library.

| Area | Files |
| --- | --- |
| Start and settings | `main`, `common`, `device`, `configure_output`, `ndi_lib` |
| Display (DRM/KMS) | `output` (an output's state), `display`, `kms_prop`, `modes`, `buffer`, `plane`, `overlay_plane`, `output_power`, `output_service`, `frame`, `share`, `pacing`, `latency`, `soft_scanout` (screens that only show RGB: pictures converted by the CPU), `gpu_scanout` (the same on the graphics card) |
| Splash and status | `splash`, `image`, `text`, `status`, `thumb` |
| Receiving | `receiver` (an output's thread), its steps `rx_common`, `rx_follow`, `rx_standby`, `rx_discover`, `rx_sources`, `rx_search`, `rx_connect`, `rx_capture`, `rx_offer`, `rx_hx`, `rx_health` (state in `rx.h`), `source_switch`, `codec_probe`, `local_input` and `local_play` (this device's own inputs, `local_feed.h`), `play_watch` (what RTP, SRT and local streams check while they play), `audio_out`, `audio_play`, `overlay_rx` |
| H.264 decoding | `hwdec`, `hwdec_capture`, `hwdec_stream` (V4L2), `swdec` (libavcodec), `h264_sps`, `h264_rx` |
| RTP | `rtp` (packets), `rtp_play`, `rtp_net`, `rtp_depack` |
| SRT | `srt` (probe), `srt_play`, `srt_conn` (state in `srt_session.h`), `srt_rx`, `srt_url`, `srt_lib`, `srt_offer`, `ts_demux`, `s302m`, `adec` |
| Mixer | `mixer_start`, `mix_state`, `mix_sources`, `mix_rx`, `mix_av` (program and preview; its steps `mav_setup`, `mav_idle`, `mav_assign`, `mav_program`, `mav_connect`, `mav_capture`, `mav_fade`, `mav_overlay`, `mav_health`, state in `mav.h`), `mix_compose`, `multiview` (its steps `mv_setup`, `mv_receive`, `mv_frames`, `mv_draw`, state in `mv_state.h`), `mv_text`, `overlay_blend`, `uyvy`, `ndi_out`, `mix_keys` (a keyboard runs the mixer) |
| Keypads | `deck` (drivers, opening one), `deck_mirabox`, `deck_draw`, `deck_layout`, `deck_side`, `deck_thread` |
| TV control | `cec`, `remote`, `forward` (buttons without a mapping, to the source's PiNDI), `osd` (the source list on screen) |

## Adding a keypad

1. Write its driver in a new file, `deck_<model>.c` and `deck_<model>.h`,
   like `deck_mirabox.c`. The driver implements the functions of
   `struct deck_driver` (`deck.h`) for the model's USB protocol.
2. Add it to `deck_drivers[]` in `deck.c`: its USB ID, key grid and picture
   sizes.
3. Add its USB ID to `../90-pindi-deck.rules`.
4. Add the new file to the list at the top of `tests/mixer-test.c`.
