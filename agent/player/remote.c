/* The TV remote's buttons: mappings and actions. */
#include "remote.h"
#include "cec.h"
#include "device.h"
#include "osd.h"
#include "output.h"
#include "share.h"
#include "source_switch.h"

/* ------------------------------------------------------------------ remote control over HDMI-CEC
 *
 * Per output (PINDI_OUT<n>_CEC_REMOTE=1). A thread claims a playback-device address on the
 * output's CEC device once, answers what TVs ask a playback device before they pass it the remote's buttons
 * (name, power status, menu status, active source), and runs the action each button is mapped to in
 * CEC_REMOTE_FILE, one line per mapping, tab separated:
 *   <output> key <UI command code, hex> <source|next|previous|home|blank|splash> [<stream> <source IP>]
 *   <output> channel <stream> <source IP>     (Next / Previous go through these; none: the visible sources)
 * Other buttons go to the device the picture comes from, if it takes them (forward.c).
 * The last button received is in /run/pindi/out<n>.cec (seq counts them), for the web UI's Learn. */

enum { RC_SOURCE = 1, RC_NEXT, RC_PREVIOUS, RC_HOME, RC_BLANK, RC_SPLASH };

static const char *rc_action_name(int a)
{
    static const char *names[] = { "", "source", "next", "previous", "home", "blank", "splash" };
    return a > 0 && a <= RC_SPLASH ? names[a] : "";
}

/* CEC thread: (re)read the mappings for output o if the file changed. */
void rc_load(const struct output *o, struct rc_map *m)
{
    struct stat st;
    uint64_t stamp = stat(CEC_REMOTE_FILE, &st) ? 0 :
                     (uint64_t)st.st_mtim.tv_sec * 1000000000ull + (uint64_t)st.st_mtim.tv_nsec;
    if (stamp == m->stamp)
        return;
    m->stamp = stamp;
    m->nkeys = m->nch = 0;
    FILE *f = stamp ? fopen(CEC_REMOTE_FILE, "r") : NULL;
    char line[512];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *field[6] = { 0 }, *p = line;
        int nf = 0;
        while (nf < 6 && p)
            field[nf++] = strsep(&p, "\t");
        if (nf < 3 || line[0] == '#' || atoi(field[0]) != o->n)
            continue;
        if (!strcmp(field[1], "key") && nf >= 4 && m->nkeys < RC_MAX_KEYS) {
            struct rc_entry *e = &m->keys[m->nkeys];
            memset(e, 0, sizeof *e);
            e->code = (int)strtol(field[2], NULL, 16) & 0xff;
            for (int a = RC_SOURCE; a <= RC_SPLASH; a++)
                if (!strcmp(field[3], rc_action_name(a)))
                    e->action = a;
            snprintf(e->stream, sizeof e->stream, "%s", nf > 4 ? field[4] : "");
            snprintf(e->ip, sizeof e->ip, "%s", nf > 5 ? field[5] : "");
            if (e->action && (e->action != RC_SOURCE || *e->stream))
                m->nkeys++;
        } else if (!strcmp(field[1], "channel") && *field[2] && m->nch < RC_MAX_CHANNELS) {
            struct rc_entry *e = &m->ch[m->nch++];
            memset(e, 0, sizeof *e);
            snprintf(e->stream, sizeof e->stream, "%s", field[2]);
            snprintf(e->ip, sizeof e->ip, "%s", nf > 3 ? field[3] : "");
        }
    }
    if (f)
        fclose(f);
    LOG("cec: output %d: %d button%s mapped, %d channel%s%s", o->n, m->nkeys, m->nkeys == 1 ? "" : "s", m->nch,
        m->nch == 1 ? "" : "s", m->nch ? "" : " (Next / Previous: the visible sources)");
}

/* CEC thread: /run/pindi/out<n>.cec for the web UI, when it changed. */
void rc_publish(struct output *o, struct rc_state *r)
{
    char buf[640], path[64], to[256] = "";
    forward_to(o, to, sizeof to);
    pthread_mutex_lock(&o->lock);
    int hold = o->hold;
    pthread_mutex_unlock(&o->lock);
    char key[8] = ""; /* "" = no button yet */
    if (r->key >= 0)
        snprintf(key, sizeof key, "%02x", (unsigned)r->key & 0xffu); /* a CEC key code is one byte */
    snprintf(buf, sizeof buf, "state=%s\nseq=%u\nkey=%s\nhold=%s\nforward=%s\n", r->state, r->seq, key,
             hold == HOLD_BLANK ? "blank" : hold == HOLD_SPLASH ? "splash" : "", to);
    if (!strcmp(buf, r->shown))
        return;
    snprintf(r->shown, sizeof r->shown, "%s", buf);
    snprintf(path, sizeof path, RUN_DIR "/out%d.cec", o->n);
    write_file_atomic(path, buf);
}

void rc_state_set(struct output *o, struct rc_state *r, const char *state)
{
    if (strcmp(r->state, state))
        LOG("cec: output %d: %s", o->n, state);
    snprintf(r->state, sizeof r->state, "%s", state);
    rc_publish(o, r);
}

/* Ask the receiver thread for a switch (the remote's Blank or Splash ends with it). */
static void rc_request(struct output *o, const char *stream, const char *ip, const char *backup)
{
    pthread_mutex_lock(&o->lock);
    snprintf(o->rc_stream, sizeof o->rc_stream, "%s", stream);
    snprintf(o->rc_ip, sizeof o->rc_ip, "%s", ip);
    snprintf(o->rc_backup, sizeof o->rc_backup, "%s", backup);
    o->rc_pending = true;
    if (o->hold) {
        __atomic_store_n(&o->hold, HOLD_NONE, __ATOMIC_RELAXED);
        o->restore_video = true;
    }
    pthread_mutex_unlock(&o->lock);
    wake();
}

static int rc_entry_cmp(const void *a, const void *b)
{
    return strcasecmp(((const struct rc_entry *)a)->stream, ((const struct rc_entry *)b)->stream);
}

/* Next (dir 1) or previous (-1): through the channel list, else the visible NDI sources by name. */
static void rc_step(struct output *o, const struct rc_map *m, int dir)
{
    static struct rc_entry vis[RC_MAX_CHANNELS]; /* the CEC threads take turns (rc_step_mu) */
    static pthread_mutex_t rc_step_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&rc_step_mu);
    const struct rc_entry *list = m->ch;
    int n = m->nch;
    if (!n) {
        FILE *f = fopen(RUN_DIR "/sources", "r");
        char line[512];
        while (f && n < RC_MAX_CHANNELS && fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            char *url = strchr(line, '\t');
            if (url)
                *url++ = 0;
            size_t len;
            const char *st = stream_part(line, &len);
            if (!len)
                continue;
            struct rc_entry *e = &vis[n++];
            memset(e, 0, sizeof *e);
            snprintf(e->stream, sizeof e->stream, "%.*s", (int)len, st);
            if (url) /* "192.168.1.5:5961": the host */
                snprintf(e->ip, sizeof e->ip, "%.*s", (int)strcspn(url, ":"), url);
        }
        if (f)
            fclose(f);
        qsort(vis, (size_t)n, sizeof vis[0], rc_entry_cmp);
        /* The host only where two senders have a stream of the same name: a source IP restarts discovery. */
        for (int i = 0; i < n; i++)
            if ((i == 0 || strcasecmp(vis[i - 1].stream, vis[i].stream)) &&
                (i == n - 1 || strcasecmp(vis[i + 1].stream, vis[i].stream)))
                vis[i].ip[0] = 0;
        list = vis;
    }
    if (!n) {
        pthread_mutex_unlock(&rc_step_mu);
        LOG("cec: output %d: %s: no sources to choose from", o->n, dir > 0 ? "next" : "previous");
        return;
    }
    char cur[160], cur_ip[64], backup[160];
    pthread_mutex_lock(&o->lock);
    snprintf(cur, sizeof cur, "%s", o->cur_stream);
    snprintf(cur_ip, sizeof cur_ip, "%s", o->cur_ip);
    snprintf(backup, sizeof backup, "%s", o->home_backup);
    pthread_mutex_unlock(&o->lock);
    int at = -1;
    for (int i = 0; i < n && at < 0; i++)
        if (!strcasecmp(list[i].stream, cur) && (!*list[i].ip || !*cur_ip || !strcmp(list[i].ip, cur_ip)))
            at = i;
    int to = at < 0 ? (dir > 0 ? 0 : n - 1) : (at + dir + n) % n;
    struct rc_entry pick = list[to];
    osd_sources(o, list[0].stream, sizeof list[0], n, to, dir); /* the list on the screen */
    pthread_mutex_unlock(&rc_step_mu);
    rc_request(o, pick.stream, pick.ip, backup);
}

static void rc_action(struct output *o, const struct rc_map *m, const struct rc_entry *e)
{
    switch (e->action) {
    case RC_BLANK:
    case RC_SPLASH: {
        int want = e->action == RC_BLANK ? HOLD_BLANK : HOLD_SPLASH;
        pthread_mutex_lock(&o->lock);
        bool off = o->hold == want; /* pressed again: the picture back */
        __atomic_store_n(&o->hold, off ? HOLD_NONE : want, __ATOMIC_RELAXED);
        if (off)
            o->restore_video = true;
        pthread_mutex_unlock(&o->lock);
        LOG("cec: output %d: %s %s", o->n, rc_action_name(e->action), off ? "off" : "on");
        wake();
        break;
    }
    case RC_HOME: {
        char st[160], ip[64], bk[160];
        pthread_mutex_lock(&o->lock);
        snprintf(st, sizeof st, "%s", o->home_stream);
        snprintf(ip, sizeof ip, "%s", o->home_ip);
        snprintf(bk, sizeof bk, "%s", o->home_backup);
        pthread_mutex_unlock(&o->lock);
        rc_request(o, st, ip, bk);
        break;
    }
    case RC_SOURCE: {
        char bk[160];
        pthread_mutex_lock(&o->lock);
        snprintf(bk, sizeof bk, "%s", o->home_backup);
        pthread_mutex_unlock(&o->lock);
        rc_request(o, e->stream, e->ip, bk);
        break;
    }
    case RC_NEXT:
    case RC_PREVIOUS:
        rc_step(o, m, e->action == RC_NEXT ? 1 : -1);
        break;
    }
}

/* Learn in the web interface waits for a button: CTL_DIR/out<n>.learn holds until when (Unix time). Meanwhile a
 * button is only reported (out<n>.cec), not acted on or passed to the source. */
static bool rc_learning(const struct output *o)
{
    char path[64], buf[24] = "";
    snprintf(path, sizeof path, CTL_DIR "/out%d.learn", o->n);
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    if (!fgets(buf, sizeof buf, f))
        buf[0] = 0;
    fclose(f);
    return strtoll(buf, NULL, 10) > (long long)time(NULL);
}

/* A button: a mapped one acts once per press (a held button repeats its press until released). One without a mapping
 * goes to the source, with its repeats: holding it is up to the device there. msg: the CEC message's operation on. */
static void rc_press(struct output *o, struct rc_state *r, const struct rc_map *m, const uint8_t *msg, int len)
{
    int ui = msg[1];
    uint64_t now = now_ms();
    bool repeat = ui == r->last_ui && !r->released && now - r->last_ms < 800;
    r->last_ui = ui;
    r->released = false;
    r->last_ms = now;
    bool learn = rc_learning(o);
    const struct rc_entry *e = NULL;
    for (int i = 0; i < m->nkeys && !e && !learn; i++)
        if (m->keys[i].code == ui)
            e = &m->keys[i];
    r->fwd = !learn && !e && forward_cec(o, msg, len);
    if (repeat)
        return;
    r->seq++;
    r->key = ui;
    LOG("cec: output %d: button 0x%02x%s%s", o->n, ui,
        learn ? ": for Learn in the web interface" : e ? ": " : r->fwd ? ": to the source" : " (not mapped)",
        e ? rc_action_name(e->action) : "");
    if (e)
        rc_action(o, m, e);
    rc_publish(o, r);
}

static void rc_release(struct output *o, struct rc_state *r, const uint8_t *msg)
{
    r->released = true;
    if (r->fwd)
        forward_cec(o, msg, 1);
    r->fwd = false;
}

bool rc_inject(struct output *o, struct rc_state *r, const struct rc_map *m, const char *text)
{
    unsigned op, ui;
    int n = sscanf(text, "%2x:%2x", &op, &ui);
    if (n == 2 && op == CEC_MSG_USER_CONTROL_PRESSED) {
        uint8_t msg[] = { (uint8_t)op, (uint8_t)ui };
        rc_press(o, r, m, msg, 2);
        return true;
    }
    if (n == 1 && op == CEC_MSG_USER_CONTROL_RELEASED) {
        uint8_t msg[] = { (uint8_t)op };
        rc_release(o, r, msg);
        return true;
    }
    return false;
}

/* A message for us (or broadcast) from the TV or another device. */
void rc_receive(struct output *o, struct rc_state *r, const struct rc_map *m, const struct cec_msg *msg)
{
    if (msg->len < 2 || r->la < 0)
        return;
    int from = msg->msg[0] >> 4, to = msg->msg[0] & 0xf, op = msg->msg[1];
    bool bcast = to == CEC_LOG_ADDR_BROADCAST;
    uint16_t a2 = msg->len >= 4 ? (uint16_t)(msg->msg[2] << 8 | msg->msg[3]) : 0xffff;
    switch (op) {
    case CEC_MSG_USER_CONTROL_PRESSED:
        if (msg->len >= 3)
            rc_press(o, r, m, msg->msg + 1, (int)msg->len - 1);
        break;
    case CEC_MSG_USER_CONTROL_RELEASED:
        rc_release(o, r, msg->msg + 1);
        break;
    case CEC_MSG_PLAY: /* some TVs send these for their play, pause and stop buttons */
    case CEC_MSG_DECK_CONTROL:
        if (!bcast && (msg->len != 3 || !forward_cec(o, msg->msg + 1, 2))) {
            uint8_t d[] = { CEC_MSG_FEATURE_ABORT, (uint8_t)op, CEC_OP_ABORT_INCORRECT_MODE };
            cec_tx_msg(r, from, d, sizeof d);
        }
        break;
    case CEC_MSG_GIVE_OSD_NAME:
        if (!bcast) {
            uint8_t d[] = { CEC_MSG_SET_OSD_NAME, 'P', 'i', 'N', 'D', 'I' };
            cec_tx_msg(r, from, d, sizeof d);
        }
        break;
    case CEC_MSG_GIVE_DEVICE_POWER_STATUS:
        if (!bcast) {
            uint8_t d[] = { CEC_MSG_REPORT_POWER_STATUS, CEC_OP_POWER_STATUS_ON };
            cec_tx_msg(r, from, d, sizeof d);
        }
        break;
    case CEC_MSG_MENU_REQUEST: /* some TVs pass the buttons on only to a device whose menu is "activated" */
        if (!bcast) {
            uint8_t d[] = { CEC_MSG_MENU_STATUS, CEC_OP_MENU_STATE_ACTIVATED };
            cec_tx_msg(r, from, d, sizeof d);
        }
        break;
    case CEC_MSG_REQUEST_ACTIVE_SOURCE:
        if (r->active)
            cec_announce(r);
        break;
    case CEC_MSG_SET_STREAM_PATH: /* the TV switched to our input (or another one) */
    case CEC_MSG_ROUTING_INFORMATION:
        if (a2 == r->pa)
            cec_announce(r);
        else if (a2 != 0xffff)
            r->active = false;
        break;
    case CEC_MSG_ROUTING_CHANGE: {
        uint16_t to_pa = msg->len >= 6 ? (uint16_t)(msg->msg[4] << 8 | msg->msg[5]) : 0xffff;
        if (to_pa == r->pa)
            cec_announce(r);
        else if (to_pa != 0xffff)
            r->active = false;
        break;
    }
    case CEC_MSG_ACTIVE_SOURCE:
        if (a2 != r->pa)
            r->active = false;
        break;
    case CEC_MSG_FEATURE_ABORT:
    case CEC_MSG_STANDBY:
    case CEC_MSG_INACTIVE_SOURCE:
    case CEC_MSG_REPORT_PHYSICAL_ADDR:
    case CEC_MSG_DEVICE_VENDOR_ID:
    case CEC_MSG_REPORT_POWER_STATUS:
    case CEC_MSG_SET_OSD_NAME:
    case CEC_MSG_CEC_VERSION:
        break;
    default:
        if (!bcast) { /* what a playback device need not do: say so, as the standard asks */
            uint8_t d[] = { CEC_MSG_FEATURE_ABORT, (uint8_t)op, CEC_OP_ABORT_UNRECOGNIZED_OP };
            cec_tx_msg(r, from, d, sizeof d);
        }
    }
}
