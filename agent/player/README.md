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
| Display (DRM/KMS) | `output` (an output's state), `display`, `kms_prop`, `modes`, `buffer`, `plane`, `overlay_plane`, `output_power`, `output_service`, `frame`, `share`, `pacing`, `latency` |
| Splash and status | `splash`, `image`, `text`, `status`, `thumb` |
| Receiving | `receiver` (an output's thread), `source_switch`, `codec_probe`, `local_input`, `audio_out`, `audio_play`, `overlay_rx` |
| H.264 decoding | `hwdec`, `hwdec_capture`, `hwdec_stream` (V4L2), `swdec` (libavcodec), `h264_sps`, `h264_rx` |
| RTP | `rtp`, `rtp_net`, `rtp_depack` |
| SRT | `srt`, `srt_rx`, `srt_url`, `srt_lib`, `srt_offer`, `ts_demux`, `s302m`, `adec` |
| Mixer | `mixer_start`, `mix_state`, `mix_sources`, `mix_rx`, `mix_av` (program and preview), `mix_compose`, `multiview`, `mv_text`, `overlay_blend`, `uyvy`, `ndi_out` |
| Keypads | `deck` (drivers, opening one), `deck_mirabox`, `deck_draw`, `deck_layout`, `deck_side`, `deck_thread` |
| TV control | `cec`, `remote` |

## Adding a keypad

1. Write its driver in a new file, `deck_<model>.c` and `deck_<model>.h`,
   like `deck_mirabox.c`. The driver implements the functions of
   `struct deck_driver` (`deck.h`) for the model's USB protocol.
2. Add it to `deck_drivers[]` in `deck.c`: its USB ID, key grid and picture
   sizes.
3. Add its USB ID to `../90-pindi-deck.rules`.
4. Add the new file to the list at the top of `tests/mixer-test.c`.
