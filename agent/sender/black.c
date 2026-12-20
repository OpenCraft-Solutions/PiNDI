/* Black pictures, sent while there is no signal. */
#include "black.h"
#include "input.h"
#include "local_feed.h"

/* No picture from the device (HDMI source unplugged, device lost): send black once a second, so
 * receivers don't sit on a frozen last frame. Only while someone is connected. */
void send_black(struct input *in, NDIlib_send_instance_t send)
{
    if (!send || in->w <= 0 || in->h <= 0 || !ndi->send_get_no_connections(send, 0))
        return;
    if (!in->black) {
        size_t n = (size_t)in->w * in->h * 2;
        in->black = malloc(n);
        if (!in->black)
            return;
        for (size_t i = 0; i < n; i += 2) {
            in->black[i] = 0x80; /* U/V */
            in->black[i + 1] = 0x10; /* Y: black */
        }
    }
    NDIlib_video_frame_v2_t f = {
        .xres = in->w, .yres = in->h, .FourCC = NDIlib_FourCC_video_type_UYVY,
        .frame_rate_N = in->fps_n, .frame_rate_D = in->fps_d,
        .frame_format_type = NDIlib_frame_format_type_progressive,
        .timecode = NDIlib_send_timecode_synthesize, .p_data = in->black, .line_stride_in_bytes = in->w * 2,
    };
    ndi->send_send_video_v2(send, &f); /* synchronous: never mixed with the async capture frames */
}
