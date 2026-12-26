/* HDMI-CEC: the TV on and off, and the remote control. */
#include "cec.h"
#include "output.h"
#include "remote.h"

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
    while (running) {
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
            for (int i = 0; i < 50 && running; i++)
                usleep(100000);
            continue;
        }
        while (running) {
            struct pollfd pfd = { .fd = r.fd, .events = POLLIN | POLLPRI };
            int n = poll(&pfd, 1, 250);
            rc_load(o, m);
            if (n > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
                break; /* device gone */
            struct cec_event ev;
            while (n > 0 && (pfd.revents & POLLPRI) && !ioctl(r.fd, CEC_DQEVENT, &ev)) {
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
            while (n > 0 && (pfd.revents & POLLIN)) {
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
    free(m);
    return NULL;
}

void cec_start(void)
{
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (o->cec_remote && !o->disabled && !o->cec_thr_started &&
            !pthread_create(&o->cec_thr, NULL, cec_thread, o))
            o->cec_thr_started = true;
    }
}
