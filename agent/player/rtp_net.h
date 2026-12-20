/* RTP: URLs, sockets and headers. */
#ifndef PLAYER_RTP_NET_H
#define PLAYER_RTP_NET_H

#include "common.h"

/* ------------------------------------------------------------------ H.264 over RTP */

/* An output whose stream is "rtp://[group]:port" receives H.264 over RTP (RFC 6184) instead of NDI:
 * from another PiNDI's input sent as H.264 RTP, or any RTP sender (ffmpeg, GStreamer, OBS, hardware
 * encoders) using single NAL unit, STAP-A or FU-A packets and no B-frames. A multicast group is joined;
 * without one ("rtp://:5004") the stream is sent to this device's address. Audio: L16 on port + 2 (48 kHz
 * stereo, or the static 44.1 kHz payload types 10 and 11). RTCP sender reports on port + 1 give the
 * pictures' capture times, for the latency figure and smooth pacing. Decoding: the Pi 3/4 hardware
 * decoder, as for NDI|HX; boards without one (Pi 5) use FFmpeg's libavcodec, loaded at run time. There
 * is no back channel: after a lost packet the picture waits for the next keyframe (from PiNDI: at most a
 * second away). */

#define RTP_MAX_AU (4 << 20) /* largest picture accepted */
#define RTP_HEADROOM 1024    /* in front of a picture: room to put the parameter sets before a keyframe */
#define RTP_PAD 64           /* zeros after it (libavcodec reads ahead) */
#define RTP_LOST_MS 3000     /* no video for this long: the stream is gone */

bool rtp_url(const char *s, uint32_t *group, int *port);
int rtp_socket(uint32_t group, int port);
bool rtp_header(const uint8_t *p, size_t n, size_t *off, size_t *len);
uint32_t get32(const uint8_t *p);

#endif
