/* The mixer's state: what is on program and preview, saved and published. */
#include "mix_state.h"
#include "device.h"
#include "ndi_out.h"
#include "output.h"
#include "share.h"

const char *const mix_role_names[] = { "", "program", "preview", "multiview" };
static const char *const mix_state_names[] = { "not found", "on the network", "connecting", "no video", "live" };

struct mixer mix = { .lock = PTHREAD_MUTEX_INITIALIZER, .ovl_lock = PTHREAD_MUTEX_INITIALIZER,
          .big_lock = PTHREAD_MUTEX_INITIALIZER };

static bool mix_read(const char *path, int *p, int *v, int *g, int *b, int *z, unsigned *trans);

/* The source's name for people: its label, else its stream name. */
const char *mix_label(int k)
{
    return *mix.src[k - 1].label ? mix.src[k - 1].label : mix.src[k - 1].stream;
}

/* Whether the keyboard's lock key has switched the keyboard and the keypad off. */
bool mix_locked(void)
{
    return __atomic_load_n(&mix.locked, __ATOMIC_RELAXED);
}

/* The overlay shown or not: the overlay of every program output. */
void mix_overlay_apply(bool on)
{
    for (int i = 0; i < nout; i++)
        if (outs[i].mix_role == MIX_PROGRAM)
            __atomic_store_n(&outs[i].ov_mute, !on, __ATOMIC_RELAXED);
    wake();
}

/* A change of what the mixer shows, from the web UI (mix_poll) or the Stream Deck. p, v: source numbers (0 or a
 * source not set up: unchanged); overlay, blank, freeze: 0 or 1 (-1: unchanged); fade: a new program crossfades
 * in. A new program, or BLANK going on, ends a freeze. */
void mix_set(int p, int v, int overlay, int blank, int freeze, bool fade)
{
    pthread_mutex_lock(&mix.lock);
    int old_p = mix.program, old_v = mix.preview;
    bool old_g = mix.overlay, old_b = mix.blank, old_z = mix.freeze;
    if (p >= 1 && p <= MIX_SRC && mix.src[p - 1].set)
        mix.program = p;
    if (v >= 1 && v <= MIX_SRC && mix.src[v - 1].set)
        mix.preview = v;
    if (overlay >= 0)
        mix.overlay = overlay;
    if (blank >= 0)
        mix.blank = blank;
    if (freeze >= 0)
        mix.freeze = freeze;
    if (mix.program != old_p || (mix.blank && !old_b))
        mix.freeze = false;
    bool changed = mix.program != old_p || mix.preview != old_v || mix.overlay != old_g || mix.blank != old_b ||
                   mix.freeze != old_z;
    bool shown_changed = mix.overlay != old_g || mix.blank != old_b;
    if (mix.program != old_p)
        mix.fade_req = fade && mix.fade_ms > 0;
    int np = mix.program, nv = mix.preview;
    bool ng = mix.overlay, nb = mix.blank, nz = mix.freeze;
    pthread_mutex_unlock(&mix.lock);
    if (!changed)
        return;
    if (shown_changed)
        mix_overlay_apply(ng && !nb);
    LOG("mixer: program %d (%s)%s, preview %d (%s), overlay %s%s%s", np, mix_label(np),
        np != old_p && fade ? " by crossfade" : "", nv, mix_label(nv), ng ? "on" : "off", nb ? ", BLANK" : "",
        nz ? ", FROZEN" : "");
    mix_publish();
}

/* Any thread of the mixer: take a new CTL_DIR/mixer. Numbers of sources that are not set up are ignored. */
void mix_poll(void)
{
    struct stat st;
    if (stat(CTL_DIR "/mixer", &st))
        return;
    uint64_t mtime = (uint64_t)st.st_mtim.tv_sec * 1000000000ull + (uint64_t)st.st_mtim.tv_nsec;
    pthread_mutex_lock(&mix.lock);
    bool same = mtime == mix.ctl_mtime && (uint64_t)st.st_ino == mix.ctl_ino;
    mix.ctl_mtime = mtime;
    mix.ctl_ino = (uint64_t)st.st_ino;
    pthread_mutex_unlock(&mix.lock);
    if (same)
        return;
    int p, v, g, b, z;
    unsigned trans;
    if (!mix_read(CTL_DIR "/mixer", &p, &v, &g, &b, &z, &trans))
        return;
    pthread_mutex_lock(&mix.lock);
    bool fade = trans != mix.trans;
    mix.trans = trans;
    pthread_mutex_unlock(&mix.lock);
    mix_set(p, v, g, b, z, fade);
}

/* At start: the last state the web UI asked for (it outlives a restart of the player), unless changed since
 * (on the keypad): then the state this player last reached. Which is newer is decided first: taking the web UI's
 * state writes RUN_DIR/mixer. */
void mix_restore(void)
{
    struct stat sc, sr;
    int rp, rv, rg, rb, rz;
    unsigned t;
    bool reached = !stat(RUN_DIR "/mixer", &sr) &&
                   (stat(CTL_DIR "/mixer", &sc) || sr.st_mtim.tv_sec > sc.st_mtim.tv_sec ||
                    (sr.st_mtim.tv_sec == sc.st_mtim.tv_sec && sr.st_mtim.tv_nsec > sc.st_mtim.tv_nsec)) &&
                   mix_read(RUN_DIR "/mixer", &rp, &rv, &rg, &rb, &rz, &t);
    mix_poll();
    if (reached)
        mix_set(rp, rv, rg, rb, rz, false);
}

/* A mixer state file (CTL_DIR/mixer or RUN_DIR/mixer): program, preview (0: not in it), overlay, blank, freeze
 * (-1: not in it), transition number. */
static bool mix_read(const char *path, int *p, int *v, int *g, int *b, int *z, unsigned *trans)
{
    *p = *v = 0;
    *g = *b = *z = -1;
    *trans = 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "program=", 8))
            *p = atoi(line + 8);
        else if (!strncmp(line, "preview=", 8))
            *v = atoi(line + 8);
        else if (!strncmp(line, "overlay=", 8))
            *g = atoi(line + 8) != 0;
        else if (!strncmp(line, "blank=", 6))
            *b = atoi(line + 6) != 0;
        else if (!strncmp(line, "freeze=", 7))
            *z = atoi(line + 7) != 0;
        else if (!strncmp(line, "trans=", 6))
            *trans = (unsigned)strtoul(line + 6, NULL, 10);
    }
    fclose(f);
    return true;
}

/* RUN_DIR/mixer for the web UI and the API, when it changed. */
void mix_publish(void)
{
    char buf[sizeof mix.published];
    pthread_mutex_lock(&mix.lock);
    size_t len = (size_t)snprintf(buf, sizeof buf, "program=%d\npreview=%d\noverlay=%d\nblank=%d\nfreeze=%d\n%s",
                                  mix.program, mix.preview, mix.overlay, mix.blank, mix.freeze,
                                  __atomic_load_n(&mix.behind, __ATOMIC_RELAXED) ? "behind=1\n" : "");
    static const char *const ndi_keys[3] = { "program", "preview", "multiview" };
    for (int i = 0; i < 3 && len < sizeof buf; i++)
        if (mix.ndi[i].started)
            len += (size_t)snprintf(buf + len, sizeof buf - len, "ndi_%s=%d\n", ndi_keys[i],
                                    __atomic_load_n(&mix.ndi[i].conns, __ATOMIC_RELAXED));
    for (int k = 1; k <= MIX_SRC && len < sizeof buf; k++) {
        if (!mix.src[k - 1].set)
            continue;
        int lvl = mix.lvl_av[k - 1] > mix.lvl_mv[k - 1] ? mix.lvl_av[k - 1] : mix.lvl_mv[k - 1];
        if (lvl < MS_VISIBLE && mix.visible[k - 1])
            lvl = MS_VISIBLE;
        len += (size_t)snprintf(buf + len, sizeof buf - len, "src%d=%s\t%s\n", k, mix_state_names[lvl],
                                lvl == MS_LIVE ? mix.vid[k - 1] : "");
    }
    bool write = strcmp(buf, mix.published) != 0;
    if (write)
        snprintf(mix.published, sizeof mix.published, "%s", buf);
    pthread_mutex_unlock(&mix.lock);
    if (write)
        write_file_atomic(RUN_DIR "/mixer", buf);
}
