# pindi-sender

Outgoing streams from this device's capture inputs (USB HDMI capture
devices and CSI-2 HDMI bridges): NDI, NDI|HX, H.264 over RTP or SRT. One
program, built from the files in this folder. `install.sh` builds and
installs it on the device (`/usr/local/bin/pindi-sender`, run by
`pindi-sender.service`). To build it while working on it, run `make` here
(NDI headers in `/usr/local/include/ndi`, or `make NDI=<dir>`).

Each file does one job. `x.c` keeps everything private (`static`) unless
another file uses it, and `x.h` declares what other files can use. Every
header includes `common.h` first: logging, settings, the clock and the NDI
library. `main.c` describes the settings.

| Area | Files |
| --- | --- |
| Start and state | `main`, `common`, `device`, `input` (an input's state), `input_thread`, `status`, `eval_watch` |
| Tally | `tally` (on air or on preview, from NDI and the network, and its light on GPIO pins), `tally_net` (listens for a switcher's), `tsl` (TSL UMD messages) |
| Control | `cec_out` (the TVs' remote buttons to a captured device, through a USB-CEC adapter and libCEC's `cec-client`) |
| Capture | `capture` (the capture loop; its steps `cap_open`, `cap_start`, `cap_frame`, `cap_report`, state in `cap.h`), `capture_mode`, `camera_ctrl`, `csi`, `csi_graph`, `black` |
| Pictures | `pipeline`, `ndi_frames`, `worker` (the decode threads), `worker_job` (one frame's work), `worker_mjpeg`, `worker_raw`, `worker_publish` (to the local feed and NDI, in order), `pixel`, `deflicker`, `df_turn`, `thumb`, `local_feed` |
| NDI and NDI\|HX | `ndi_send`, `hx_step`, `hwenc`, `hwenc_send` |
| RTP | `rtp_out`, `rtp_packet`, `rtp_send`, `alt_send` |
| SRT | `srt`, `srt_url`, `srt_lib`, `srt_peer`, `srt_send`, `ts_mux` |
| Sound | `audio` (an input's audio thread; a card's capture in `audio_card`, `audio_clock`, `audio_report`, state in `audio_cap.h`), `audio_dev` |

`local_feed` is the shared memory that `pindi-player` (`../player/local_input.c`)
and `pindi-recorder` read: keep them in step when it changes.
