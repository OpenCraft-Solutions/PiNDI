/* The buttons of the TVs' remotes that show an input, to the device it captures.
 *
 * PINDI_IN<n>_REMOTE says where they go: "cec", through the USB-CEC adapter (Pulse-Eight) PINDI_IN<n>_CEC names,
 * between the device and the capture card; "bluetooth", to pindi-bt-remote, which is a Bluetooth remote paired with
 * the device (web/bt_remote.py: BT_REMOTE_SOCKET, the same message). A PiNDI decoder that shows the input passes on
 * what its TV's remote sends (pindi-player's forward.c):
 *     <pindi_cec version="1" message="44:01"/>
 * the CEC message without its address byte, as NDI metadata, over its SRT connection, or from this device through
 * the socket RUN_DIR/in<n>.cec. Only buttons and playing are taken, never power, volume or input selection.
 *
 * The adapter is driven by libCEC's cec-client, as a program of its own: to the device this is the TV it is connected
 * to (logical address 0), whose remote it obeys. What the device says tells its address. */
#include "cec_out.h"
#include "input.h"
#include "srt_lib.h"
#include "srt_peer.h"

#include <sys/prctl.h>
#include <sys/un.h>
#include <sys/wait.h>

#define CEC_RETRY_MS 5000
#define CEC_PER_SECOND 20 /* more than that isn't a hand on a remote, and the CEC line is slow */

struct cec_out {
    struct input *in;
    pid_t pid;        /* cec-client, 0 = not running */
    int to, from;     /* its standard input and output */
    bool ready;
    uint64_t retry_at, ask_at;
    int target;       /* the device's logical address, -1 = not known yet */
    bool active;      /* it said it is the active source: certain */
    char line[512];   /* its output so far, up to the end of the line */
    size_t nline;
    int sock;
    uint8_t last[16]; /* the message sent last */
    int nlast;
    uint64_t last_ms, second;
    int sent;         /* in this second */
    bool told;        /* the first button is in the log */
    int bt;           /* REMOTE_BT: a socket to pindi-bt-remote */
};

static void cec_say(struct cec_out *c, const char *state)
{
    struct input *in = c->in;
    pthread_mutex_lock(&in->lock);
    bool news = strcmp(in->cec_state, state);
    snprintf(in->cec_state, sizeof in->cec_state, "%s", state);
    pthread_mutex_unlock(&in->lock);
    if (news)
        LOG("input %d: cec: %s", in->n, state);
}

/* "<pindi_cec version="1" message="44:01"/>" -> its bytes in msg: how many, 0 if it isn't one we take. */
static int cec_parse(const char *s, size_t n, uint8_t msg[16])
{
    static const char head[] = "<pindi_cec version=\"1\" message=\"";
    size_t h = sizeof head - 1;
    if (n <= h || memcmp(s, head, h))
        return 0;
    int len = 0;
    for (size_t i = h;; i += 3) {
        if (i + 2 >= n || !isxdigit((unsigned char)s[i]) || !isxdigit((unsigned char)s[i + 1]) || len == 15)
            return 0;
        char hex[3] = { s[i], s[i + 1], 0 };
        msg[len++] = (uint8_t)strtoul(hex, NULL, 16);
        if (s[i + 2] == '"')
            break;
        if (s[i + 2] != ':')
            return 0;
    }
    switch (msg[0]) {
    case 0x44: /* User Control Pressed */
        if (len < 2)
            return 0;
        switch (msg[1]) { /* the TV's own: sound and input select, power, volume, mute */
        case 0x33: case 0x34: case 0x40: case 0x41: case 0x42: case 0x43: case 0x65: case 0x66: case 0x69:
        case 0x6a: case 0x6b: case 0x6c: case 0x6d:
            return 0;
        }
        return len;
    case 0x45: /* User Control Released */
        return len == 1 ? len : 0;
    case 0x41: /* Play */
    case 0x42: /* Deck Control */
        return len == 2 ? len : 0;
    }
    return 0;
}

static void cec_write(struct cec_out *c, const char *s)
{
    if (c->pid && write(c->to, s, strlen(s)) < 0 && errno != EAGAIN)
        LOG("input %d: cec: cec-client: %s", c->in->n, strerror(errno));
}

/* REMOTE_BT: "key 44:01" to pindi-bt-remote, which turns it into the Bluetooth remote's key. */
static void bt_send(struct cec_out *c, const uint8_t *msg, int len)
{
    char text[64];
    int k = snprintf(text, sizeof text, "key ");
    for (int i = 0; i < len; i++)
        k += snprintf(text + k, sizeof text - (size_t)k, "%s%02x", i ? ":" : "", msg[i]);
    struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = BT_REMOTE_SOCKET };
    if (sendto(c->bt, text, (size_t)k, 0, (struct sockaddr *)&a, sizeof a) != k)
        cec_say(c, errno == ENOENT || errno == ECONNREFUSED ? "Bluetooth remote: not running" :
                   "Bluetooth remote: cannot reach it");
    else
        cec_say(c, "passing buttons to the Bluetooth remote");
}

/* A button from a decoder, to the device. */
static void cec_button(struct cec_out *c, const char *s, size_t n)
{
    uint8_t msg[16];
    int len = cec_parse(s, n, msg);
    if (!len || (!c->ready && c->in->remote != REMOTE_BT))
        return;
    uint64_t now = now_ms();
    bool same = len == c->nlast && !memcmp(msg, c->last, (size_t)len);
    if (same && now - c->last_ms < 150) /* held: the device needs a repeat every 0.5 s only */
        return;
    if (now - c->second >= 1000) {
        c->second = now;
        c->sent = 0;
    }
    bool release = msg[0] == 0x45 && c->nlast && c->last[0] != 0x45; /* never dropped: the button would stay held */
    if (!release && ++c->sent > CEC_PER_SECOND)
        return;
    if (c->in->remote == REMOTE_BT) {
        bt_send(c, msg, len);
    } else {
        char cmd[64];
        int k = snprintf(cmd, sizeof cmd, "tx 0%x", c->target < 0 ? 4 : c->target);
        for (int i = 0; i < len; i++)
            k += snprintf(cmd + k, sizeof cmd - (size_t)k, ":%02x", msg[i]);
        snprintf(cmd + k, sizeof cmd - (size_t)k, "\n");
        cec_write(c, cmd);
    }
    if (msg[0] != 0x45 && !c->told) {
        c->told = true;
        LOG("input %d: cec: first button from a TV's remote (%02x:%02x)", c->in->n, msg[0], msg[1]);
    }
    memcpy(c->last, msg, (size_t)len);
    c->nlast = len;
    c->last_ms = now;
}

/* Who is there? What answers is the device: the active source, else whoever says anything. */
static void cec_ask(struct cec_out *c, uint64_t now)
{
    cec_write(c, "tx 0f:85\n"); /* Request Active Source */
    if (c->target < 0)
        cec_write(c, "tx 04:83\ntx 08:83\ntx 01:83\ntx 03:83\n"); /* Give Physical Address: players, recorder, tuner */
    c->ask_at = now + (c->target < 0 ? 10000 : 60000);
}

static void cec_say_ready(struct cec_out *c)
{
    char st[96];
    if (c->target < 0)
        snprintf(st, sizeof st, "ready (no answer from the device yet)");
    else
        snprintf(st, sizeof st, "ready: the device answers (CEC address %d)", c->target);
    cec_say(c, st);
}

/* A line of cec-client's. ">> 4f:82:10:00" is a message it received. */
static void cec_line(struct cec_out *c, const char *s)
{
    if (strstr(s, "waiting for input") && !c->ready) {
        c->ready = true;
        cec_say_ready(c);
        cec_ask(c, now_ms());
        return;
    }
    const char *p = strstr(s, ">> ");
    unsigned head, op = 0;
    if (!strstr(s, "TRAFFIC") || !p || sscanf(p + 3, "%2x:%2x", &head, &op) < 1)
        return;
    int from = (int)(head >> 4);
    if (!from || from == 15 || (from == 5 && op != 0x82)) /* the TV (us), nobody, a sound system */
        return;
    if (op != 0x82 && (c->active || c->target >= 0))
        return;
    c->active |= op == 0x82;
    c->target = from;
    if (c->ready)
        cec_say_ready(c);
}

/* End cec-client, within about 1.5 s: how it ended (as waitpid's). */
static int cec_stop(struct cec_out *c)
{
    int st = 0;
    if (!c->pid)
        return 0;
    close(c->to);
    close(c->from);
    kill(c->pid, SIGINT);
    for (int i = 0; waitpid(c->pid, &st, WNOHANG) == 0; i++) {
        if (i == 75)
            kill(c->pid, SIGKILL);
        usleep(20000);
    }
    c->pid = 0;
    c->ready = false;
    return st;
}

static void cec_start(struct cec_out *c, uint64_t now)
{
    const char *dev = c->in->cec_dev;
    c->retry_at = now + CEC_RETRY_MS;
    if (access(dev, R_OK | W_OK)) {
        cec_say(c, errno == EACCES ? "no permission to use the CEC adapter" : "the CEC adapter is not connected");
        return;
    }
    int a[2], b[2];
    if (pipe2(a, O_CLOEXEC))
        return;
    if (pipe2(b, O_CLOEXEC)) {
        close(a[0]);
        close(a[1]);
        return;
    }
    pid_t me = getpid(), pid = fork();
    if (!pid) {
        /* It closes the adapter properly on SIGINT only; systemd's SIGTERM is for us, we then end it. */
        prctl(PR_SET_PDEATHSIG, SIGINT); /* never left behind with the adapter */
        signal(SIGTERM, SIG_IGN);
        signal(SIGINT, SIG_DFL);
        if (getppid() != me || dup2(a[0], 0) < 0 || dup2(b[1], 1) < 0 || dup2(b[1], 2) < 0)
            _exit(126);
        /* -t x: a TV; -d 9: errors and the messages on the line */
        execlp("cec-client", "cec-client", "-t", "x", "-o", "PiNDI", "-d", "9", dev, (char *)NULL);
        _exit(127);
    }
    close(a[0]);
    close(b[1]);
    if (pid < 0) {
        close(a[1]);
        close(b[0]);
        return;
    }
    fcntl(a[1], F_SETFL, O_NONBLOCK);
    fcntl(b[0], F_SETFL, O_NONBLOCK);
    c->pid = pid;
    c->to = a[1];
    c->from = b[0];
    c->nline = 0;
    c->target = -1;
    c->active = c->ready = false;
}

static void cec_ended(struct cec_out *c, uint64_t now)
{
    int st = cec_stop(c);
    c->retry_at = now + CEC_RETRY_MS;
    cec_say(c, WIFEXITED(st) && WEXITSTATUS(st) == 127 ?
               "cec-client is not installed (package cec-utils: run install.sh with internet access)" :
               "cannot use the CEC adapter (trying again)");
}

static void cec_output(struct cec_out *c, uint64_t now)
{
    char buf[1024];
    ssize_t n = read(c->from, buf, sizeof buf);
    if (!n || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        cec_ended(c, now);
        return;
    }
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            c->line[c->nline] = 0;
            c->nline = 0;
            cec_line(c, c->line);
        } else if (c->nline < sizeof c->line - 1) {
            c->line[c->nline++] = buf[i];
        }
    }
}

/* Buttons from the SRT receivers (a PiNDI that plays the offer). Nothing else comes back over SRT. */
static void cec_from_srt(struct cec_out *c)
{
    struct srt_out *s = &c->in->s;
    char buf[8][128];
    int n[8], k = 0;
    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < s->npeers; i++)
        for (int r = 0; r < 4 && k < 8; r++) {
            char m[1500];
            int len = srt.recvmsg(s->peer[i], m, sizeof m);
            if (len <= 0)
                break;
            if ((size_t)len < sizeof buf[k]) {
                memcpy(buf[k], m, (size_t)len);
                n[k++] = len;
            }
        }
    pthread_mutex_unlock(&s->mu);
    for (int i = 0; i < k; i++)
        cec_button(c, buf[i], (size_t)n[i]);
}

static void cec_from_ndi(struct cec_out *c)
{
    NDIlib_metadata_frame_t md;
    for (int i = 0; i < 16 && ndi->send_capture(c->in->send, &md, 0) == NDIlib_frame_type_metadata; i++) {
        if (md.p_data)
            cec_button(c, md.p_data, strlen(md.p_data));
        ndi->send_free_metadata(c->in->send, &md);
    }
}

static int cec_socket(const char *path)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof a)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

void *cec_thread(void *arg)
{
    struct input *in = arg;
    struct cec_out c = { .in = in, .target = -1, .bt = -1 };
    char path[64];
    snprintf(path, sizeof path, RUN_DIR "/in%d.cec", in->n);
    c.sock = cec_socket(path);
    if (in->remote == REMOTE_BT) {
        c.bt = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        cec_say(&c, "ready: buttons go to the Bluetooth remote");
    }
    while (running) {
        uint64_t now = now_ms();
        if (in->remote == REMOTE_CEC && !c.pid && now >= c.retry_at)
            cec_start(&c, now);
        if (c.ready && now >= c.ask_at)
            cec_ask(&c, now);
        struct pollfd pf[2] = { { .fd = c.sock, .events = POLLIN }, { .fd = c.pid ? c.from : -1, .events = POLLIN } };
        poll(pf, 2, 20); /* (NDI and SRT are looked at this often) */
        if (pf[0].revents) {
            char m[128];
            ssize_t n = recv(c.sock, m, sizeof m, 0);
            if (n > 0)
                cec_button(&c, m, (size_t)n);
        }
        if (pf[1].revents)
            cec_output(&c, now);
        if (in->send)
            cec_from_ndi(&c);
        if (in->s.thr_on)
            cec_from_srt(&c);
    }
    cec_stop(&c);
    unlink(path);
    if (c.sock >= 0)
        close(c.sock);
    if (c.bt >= 0)
        close(c.bt);
    return NULL;
}
