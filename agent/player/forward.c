/* The TV remote's buttons, passed on to the device the picture comes from.
 *
 * Buttons that aren't mapped (remote.c) go back to the sender of what the output shows, when it is a PiNDI whose
 * input takes them (pindi-sender's cec_out.c). It says so in its NDI connection metadata:
 *     <pindi_cec version="1"/>
 * and a button is then sent to it as the HDMI-CEC message the TV sent, without the address byte:
 *     <pindi_cec version="1" message="44:01"/>
 * as NDI metadata, over the SRT connection while its offer of H.264 over SRT is played, or through a socket in
 * RUN_DIR for an input of this device. Never: volume, power and choosing inputs, which are the TV's own. */
#include "forward.h"
#include "output.h"
#include "srt_lib.h"

#include <sys/un.h>

static pthread_mutex_t fwd_mu = PTHREAD_MUTEX_INITIALIZER; /* every output's fwd */

bool forward_offered(const char *md)
{
    const char *p = md ? strstr(md, "<pindi_cec ") : NULL;
    const char *end = p ? strchr(p, '>') : NULL, *m = p ? strstr(p, "message=") : NULL;
    return end && (!m || m > end);
}

/* Another source: nothing is known of it yet. */
void forward_new(struct output *o, const char *name)
{
    pthread_mutex_lock(&fwd_mu);
    o->fwd = (struct forward){ .way = FWD_NONE };
    snprintf(o->fwd.name, sizeof o->fwd.name, "%s", name);
    pthread_mutex_unlock(&fwd_mu);
}

/* The source takes buttons, over this NDI connection. */
void forward_ndi(struct output *o, NDIlib_recv_instance_t recv)
{
    pthread_mutex_lock(&fwd_mu);
    o->fwd.accepts = true;
    o->fwd.recv = recv;
    o->fwd.way = FWD_NDI;
    pthread_mutex_unlock(&fwd_mu);
}

/* The same source, now over SRT (its offer). */
void forward_srt(struct output *o, int sock)
{
    pthread_mutex_lock(&fwd_mu);
    if (o->fwd.accepts) {
        o->fwd.sock = sock;
        o->fwd.way = FWD_SRT;
    }
    pthread_mutex_unlock(&fwd_mu);
}

/* An input of this device: feed is its in<n>.local, next to it is in<n>.cec if it takes buttons. */
void forward_local(struct output *o, const char *feed, const char *name)
{
    size_t k = strlen(feed);
    forward_new(o, name);
    if (k < 6 || strcmp(feed + k - 6, ".local"))
        return;
    pthread_mutex_lock(&fwd_mu);
    snprintf(o->fwd.path, sizeof o->fwd.path, "%.*s.cec", (int)(k - 6), feed);
    o->fwd.way = FWD_LOCAL;
    pthread_mutex_unlock(&fwd_mu);
}

/* Before the connection it goes over is closed. */
void forward_none(struct output *o)
{
    pthread_mutex_lock(&fwd_mu);
    o->fwd.way = FWD_NONE;
    pthread_mutex_unlock(&fwd_mu);
}

/* The output whose receiver this one shows (itself, unless it follows another). */
static struct output *forward_owner(struct output *o)
{
    pthread_mutex_lock(&share_mu);
    struct output *l = o->leader;
    pthread_mutex_unlock(&share_mu);
    return l ? l : o;
}

/* Does what the output shows take buttons? Its name. */
bool forward_to(struct output *o, char *name, size_t n)
{
    if (!o->cec_forward)
        return false;
    o = forward_owner(o);
    pthread_mutex_lock(&fwd_mu);
    bool ok = o->fwd.way == FWD_LOCAL ? !access(o->fwd.path, W_OK) : o->fwd.way != FWD_NONE;
    if (ok)
        snprintf(name, n, "%s", o->fwd.name);
    pthread_mutex_unlock(&fwd_mu);
    return ok;
}

/* The TV's own buttons: power, volume and mute, choosing an input. */
static bool forward_tvs_own(int ui)
{
    return ui == 0x33 || ui == 0x34 || ui == 0x40 || (ui >= 0x41 && ui <= 0x43) || ui == 0x65 || ui == 0x66 ||
           ui == 0x69 || ui == 0x6a || (ui >= 0x6b && ui <= 0x6d);
}

static bool forward_local_send(const char *path, const char *text, size_t n)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    bool ok = fd >= 0 && sendto(fd, text, n, 0, (struct sockaddr *)&a, sizeof a) == (ssize_t)n;
    if (fd >= 0)
        close(fd);
    return ok;
}

/* msg: opcode and operands. False: not sent (the source takes none, or it isn't for it). */
bool forward_cec(struct output *o, const uint8_t *msg, int len)
{
    if (!o->cec_forward || len < 1 || len > 15 || (msg[0] == 0x44 && (len < 2 || forward_tvs_own(msg[1]))))
        return false;
    char text[120];
    int n = snprintf(text, sizeof text, "<pindi_cec version=\"1\" message=\"");
    for (int i = 0; i < len; i++)
        n += snprintf(text + n, sizeof text - (size_t)n, "%s%02x", i ? ":" : "", msg[i]);
    n += snprintf(text + n, sizeof text - (size_t)n, "\"/>");
    o = forward_owner(o);
    bool ok = false;
    pthread_mutex_lock(&fwd_mu);
    if (o->fwd.way == FWD_NDI) {
        NDIlib_metadata_frame_t f = { .length = 0, .timecode = NDIlib_send_timecode_synthesize, .p_data = text };
        ok = ndi->recv_send_metadata(o->fwd.recv, &f);
    } else if (o->fwd.way == FWD_SRT) {
        ok = srt.sendmsg2(o->fwd.sock, text, n, NULL) == n;
    } else if (o->fwd.way == FWD_LOCAL) {
        ok = forward_local_send(o->fwd.path, text, (size_t)n);
    }
    pthread_mutex_unlock(&fwd_mu);
    return ok;
}
