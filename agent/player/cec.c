/* HDMI-CEC: the TV on and off, and the remote control. */
#include "cec.h"
#include "output.h"
#include "remote.h"

#include <sys/un.h>

/* HDMI-CEC device of this output's port (cec0 = HDMI-A-1, cec1 = HDMI-A-2). */
static void cec_dev(const struct output *o, char *dev, size_t n)
{
    int port = 1;
    sscanf(o->conn_name, "HDMI-A-%d", &port);
    snprintf(dev, n, "/dev/cec%d", port > 0 ? port - 1 : 0);
}

/* HDMI-CEC to the TV on this output's port, in the background: cec-ctl first claims a playback-device address,
 * then sends the command. A wake also tells everyone we are the source to show (Active Source, with the physical
 * address cec-ctl reports), so the TV changes to our input. With the remote control on, its thread owns the device
 * and sends both (tx). */
static void cec_do(struct output *o, const char *cmd, int tx)
{
    if (o->cec_remote) {
        LOG("cec: output %d: %s", o->n, cmd);
        __atomic_store_n(&o->cec_tx, tx, __ATOMIC_RELAXED);
        return;
    }
    char dev[32], line[768];
    cec_dev(o, dev, sizeof dev);
    if (access(dev, F_OK)) {
        LOG("cec: output %d: %s not present", o->n, dev);
        return;
    }
    int len = snprintf(line, sizeof line, "cec-ctl -d %s --playback -o PiNDI >/dev/null 2>&1; cec-ctl -d %s --to 0 "
                       "%s >/dev/null 2>&1", dev, dev, cmd);
    if (tx == CEC_TX_WAKE)
        snprintf(line + len, sizeof line - (size_t)len, "; pa=$(cec-ctl -d %s 2>/dev/null | sed -n "
                 "'s/^[[:space:]]*Physical Address[[:space:]]*: *\\([0-9a-f.]*\\)[[:space:]]*$/\\1/p'); "
                 "[ -n \"$pa\" ] && [ \"$pa\" != f.f.f.f ] && cec-ctl -d %s --to 15 --active-source phys-addr=$pa "
                 ">/dev/null 2>&1", dev, dev);
    LOG("cec: output %d: %s", o->n, cmd);
    if (fork() == 0) {
        execl("/bin/sh", "sh", "-c", line, (char *)NULL);
        _exit(1);
    }
}

/* The automatic standby and wake: only with PINDI_OUT<n>_CEC=1. */
void cec_send(struct output *o, const char *cmd, int tx)
{
    if (o->cec)
        cec_do(o, cmd, tx);
}

/* The screen turned on or off from the web interface or the API: always, that is what was asked for. */
void cec_power(struct output *o, bool on)
{
    cec_do(o, on ? "--image-view-on" : "--standby", on ? CEC_TX_WAKE : CEC_TX_STANDBY);
}

void cec_tx_msg(struct rc_state *r, int to, const uint8_t *data, int len)
{
    if (r->la < 0 || len < 1 || len > 15)
        return;
    struct cec_msg m;
    memset(&m, 0, sizeof m);
    m.len = 1 + (uint32_t)len;
    m.msg[0] = (uint8_t)(r->la << 4 | (to & 0xf));
    memcpy(m.msg + 1, data, (size_t)len);
    ioctl(r->fd, CEC_TRANSMIT, &m); /* non-blocking: the result comes back through CEC_RECEIVE (ignored) */
}

/* Tell everyone we are the source to show (the TV then sends us the remote's buttons). */
void cec_announce(struct rc_state *r)
{
    uint8_t d[] = { CEC_MSG_ACTIVE_SOURCE, (uint8_t)(r->pa >> 8), (uint8_t)r->pa };
    cec_tx_msg(r, CEC_LOG_ADDR_BROADCAST, d, sizeof d);
    r->active = true;
}

/* Claim a playback-device address named PiNDI, unless the device already has exactly that (cec-ctl). */
static bool cec_configure(int fd)
{
    struct cec_log_addrs la;
    memset(&la, 0, sizeof la);
    if (!ioctl(fd, CEC_ADAP_G_LOG_ADDRS, &la) && la.num_log_addrs == 1 &&
        la.log_addr_type[0] == CEC_LOG_ADDR_TYPE_PLAYBACK && !strcmp(la.osd_name, "PiNDI"))
        return true;
    memset(&la, 0, sizeof la);
    ioctl(fd, CEC_ADAP_S_LOG_ADDRS, &la); /* clear first: the kernel refuses to change a configured one */
    la.cec_version = CEC_OP_CEC_VERSION_1_4;
    la.vendor_id = CEC_VENDOR_ID_NONE;
    la.num_log_addrs = 1;
    la.flags = CEC_LOG_ADDRS_FL_ALLOW_UNREG_FALLBACK;
    snprintf(la.osd_name, sizeof la.osd_name, "PiNDI");
    la.log_addr_type[0] = CEC_LOG_ADDR_TYPE_PLAYBACK;
    la.primary_device_type[0] = CEC_OP_PRIM_DEVTYPE_PLAYBACK;
    la.all_device_types[0] = CEC_OP_ALL_DEVTYPE_PLAYBACK;
    return !ioctl(fd, CEC_ADAP_S_LOG_ADDRS, &la);
}

/* The web interface's remote (/remote/<n>) sends its buttons to RUN_DIR/out<n>.keys: those of the TV remote
 * ("44:01", "45": as if from the TV, see rc_inject) and the TV's own ("tv:41": volume up, down, mute), which go
 * to the TV. Only root (the web interface's broker) can send to it. */
static int keys_open(const struct output *o)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, RUN_DIR "/out%d.keys", o->n);
    unlink(a.sun_path);
    int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s >= 0 && (bind(s, (struct sockaddr *)&a, sizeof a) || chmod(a.sun_path, 0600))) {
        LOG("cec: output %d: %s: %s", o->n, a.sun_path, strerror(errno));
        close(s);
        s = -1;
    }
    return s;
}

/* A TV button (volume up 0x41, down 0x42, mute 0x43) to the TV: through our own address when the remote control
 * owns the device, else with cec-ctl. */
static void tv_key(struct output *o, struct rc_state *r, unsigned ui)
{
    static const char *names[] = { "volume-up", "volume-down", "mute" };
    if (ui < 0x41 || ui > 0x43)
        return;
    if (r->fd >= 0 && r->la >= 0) {
        uint8_t press[] = { CEC_MSG_USER_CONTROL_PRESSED, (uint8_t)ui }, release[] = { CEC_MSG_USER_CONTROL_RELEASED };
        cec_tx_msg(r, CEC_LOG_ADDR_TV, press, sizeof press);
        cec_tx_msg(r, CEC_LOG_ADDR_TV, release, sizeof release);
        LOG("cec: output %d: %s to the TV", o->n, names[ui - 0x41]);
        return;
    }
    if (o->cec_remote)
        return; /* its device isn't ready: nothing else may use it */
    char dev[32], cmd[160];
    cec_dev(o, dev, sizeof dev);
    snprintf(cmd, sizeof cmd, "--user-control-pressed ui-cmd=%s >/dev/null 2>&1; cec-ctl -d %s --to 0 "
             "--user-control-released", names[ui - 0x41], dev);
    cec_do(o, cmd, 0);
}

static void keys_read(struct output *o, struct rc_state *r, const struct rc_map *m, int ks)
{
    char buf[32];
    ssize_t n;
    while (ks >= 0 && (n = recv(ks, buf, sizeof buf - 1, 0)) > 0) {
        buf[n] = 0;
        unsigned ui;
        if (sscanf(buf, "tv:%2x", &ui) == 1)
            tv_key(o, r, ui);
        else
            rc_inject(o, r, m, buf);
    }
}

/* Every output has this thread, for the web interface's remote; with the TV remote on (PINDI_OUT<n>_CEC_REMOTE=1)
 * it also owns the output's CEC device: the TV's buttons, standby and wake. */
static void *cec_thread(void *arg)
{
    struct output *o = arg;
    struct rc_map *m = calloc(1, sizeof *m);
    struct rc_state r = { .fd = -1, .la = -1, .pa = 0xffff, .last_ui = -1, .key = -1 };
    if (!m)
        return NULL;
    m->stamp = 1;
    char dev[32], text[160];
    cec_dev(o, dev, sizeof dev);
    int ks = keys_open(o);
    while (running && !o->cec_remote) { /* the web interface's remote only */
        rc_load(o, m);
        rc_state_set(o, &r, "the TV remote is off (the web interface's remote works)");
        struct pollfd pfd = { .fd = ks, .events = POLLIN };
        if (poll(&pfd, ks >= 0 ? 1 : 0, 250) > 0)
            keys_read(o, &r, m, ks);
        rc_publish(o, &r);
    }
    while (running && o->cec_remote) {
        rc_load(o, m);
        r.fd = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        uint32_t mode = CEC_MODE_INITIATOR | CEC_MODE_FOLLOWER;
        struct cec_caps caps;
        memset(&caps, 0, sizeof caps);
        if (r.fd < 0 || ioctl(r.fd, CEC_ADAP_G_CAPS, &caps) || !(caps.capabilities & CEC_CAP_LOG_ADDRS) ||
            ioctl(r.fd, CEC_S_MODE, &mode) || !cec_configure(r.fd)) {
            snprintf(text, sizeof text, "no HDMI-CEC on %s (%s)", dev, r.fd < 0 ? strerror(errno) : "cannot use it");
            rc_state_set(o, &r, text);
            if (r.fd >= 0)
                close(r.fd);
            r.fd = -1;
            for (int i = 0; i < 20 && running; i++) { /* the web interface's remote still works */
                struct pollfd pfd = { .fd = ks, .events = POLLIN };
                if (poll(&pfd, ks >= 0 ? 1 : 0, 250) > 0)
                    keys_read(o, &r, m, ks);
                rc_publish(o, &r);
            }
            continue;
        }
        while (running) {
            struct pollfd pfd[2] = { { .fd = r.fd, .events = POLLIN | POLLPRI }, { .fd = ks, .events = POLLIN } };
            int n = poll(pfd, ks >= 0 ? 2 : 1, 250);
            rc_load(o, m);
            if (n > 0 && (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL)))
                break; /* device gone */
            if (n > 0 && (pfd[1].revents & POLLIN))
                keys_read(o, &r, m, ks);
            struct cec_event ev;
            while (n > 0 && (pfd[0].revents & POLLPRI) && !ioctl(r.fd, CEC_DQEVENT, &ev)) {
                if (ev.event != CEC_EVENT_STATE_CHANGE)
                    continue;
                int la = ev.state_change.log_addr_mask ? __builtin_ctz(ev.state_change.log_addr_mask) : -1;
                bool was = r.la >= 0;
                r.la = la;
                r.pa = ev.state_change.phys_addr;
                if (la >= 0) {
                    snprintf(text, sizeof text, "ready, physical address %x.%x.%x.%x%s", r.pa >> 12, r.pa >> 8 & 0xf,
                             r.pa >> 4 & 0xf, r.pa & 0xf, la == CEC_LOG_ADDR_UNREGISTERED ?
                             " (no playback-device address left: the TV may not send buttons)" : "");
                    rc_state_set(o, &r, text);
                    if (!was)
                        cec_announce(&r); /* many TVs send the buttons to the active source only */
                } else {
                    r.active = false;
                    rc_state_set(o, &r, r.pa == CEC_PHYS_ADDR_INVALID ? "waiting for the TV (no HDMI-CEC connection)"
                                                                       : "claiming an address");
                }
            }
            struct cec_msg msg;
            while (n > 0 && (pfd[0].revents & POLLIN)) {
                memset(&msg, 0, sizeof msg);
                if (ioctl(r.fd, CEC_RECEIVE, &msg))
                    break;
                if (!msg.sequence) /* not the result of one of our own transmits */
                    rc_receive(o, &r, m, &msg);
            }
            int tx = __atomic_exchange_n(&o->cec_tx, 0, __ATOMIC_RELAXED);
            if (tx == CEC_TX_STANDBY) {
                uint8_t d[] = { CEC_MSG_STANDBY };
                cec_tx_msg(&r, CEC_LOG_ADDR_TV, d, sizeof d);
            } else if (tx == CEC_TX_WAKE) {
                uint8_t d[] = { CEC_MSG_IMAGE_VIEW_ON };
                cec_tx_msg(&r, CEC_LOG_ADDR_TV, d, sizeof d);
                cec_announce(&r);
            }
            rc_publish(o, &r); /* a hold ended by a switch from the web UI, ... */
        }
        close(r.fd);
        r.fd = -1;
        r.la = -1;
        r.active = false;
    }
    if (ks >= 0)
        close(ks);
    free(m);
    return NULL;
}

void cec_start(void)
{
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (!o->disabled && !o->cec_thr_started && !pthread_create(&o->cec_thr, NULL, cec_thread, o))
            o->cec_thr_started = true;
    }
}
