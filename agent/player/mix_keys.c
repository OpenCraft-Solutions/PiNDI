/* A keyboard plugged into the device runs the mixer (PINDI_MIXER_KEYBOARD=0: left alone). Which key does what:
 * PINDI_MIXER_KEY_<action>, set on the web interface's Mixer tab. Any number of keyboards can come and go.
 *
 * The lock key makes the keyboard's other keys and the keypad's do nothing until it is pressed again (the multiview
 * and the keypad say so; the web page and the API still work). With no keyboard left to unlock it, the mixer unlocks
 * itself, and a player that restarts starts unlocked.
 *
 * They are read through /dev/input/event* (open to pindi-media by 90-pindi-keyboard.rules) and taken for the mixer
 * alone while it runs: nothing typed reaches the console, where Ctrl+Alt+Del would restart the device. */
#include "mix_keys.h"
#include "deck.h"
#include "deck_layout.h"
#include "mix_state.h"

#include <linux/input.h>
#include <sys/ioctl.h>

/* The keys' names in the settings (the web interface's: MIXER_KEYS in web/mixer.py), by their place on a US
 * keyboard. The number pad's digits and Enter count as the main ones (kb_same). */
static const struct { const char *name; uint16_t code; } kb_names[] = {
    { "a", KEY_A }, { "b", KEY_B }, { "c", KEY_C }, { "d", KEY_D }, { "e", KEY_E }, { "f", KEY_F }, { "g", KEY_G },
    { "h", KEY_H }, { "i", KEY_I }, { "j", KEY_J }, { "k", KEY_K }, { "l", KEY_L }, { "m", KEY_M }, { "n", KEY_N },
    { "o", KEY_O }, { "p", KEY_P }, { "q", KEY_Q }, { "r", KEY_R }, { "s", KEY_S }, { "t", KEY_T }, { "u", KEY_U },
    { "v", KEY_V }, { "w", KEY_W }, { "x", KEY_X }, { "y", KEY_Y }, { "z", KEY_Z },
    { "0", KEY_0 }, { "1", KEY_1 }, { "2", KEY_2 }, { "3", KEY_3 }, { "4", KEY_4 }, { "5", KEY_5 }, { "6", KEY_6 },
    { "7", KEY_7 }, { "8", KEY_8 }, { "9", KEY_9 },
    { "f1", KEY_F1 }, { "f2", KEY_F2 }, { "f3", KEY_F3 }, { "f4", KEY_F4 }, { "f5", KEY_F5 }, { "f6", KEY_F6 },
    { "f7", KEY_F7 }, { "f8", KEY_F8 }, { "f9", KEY_F9 }, { "f10", KEY_F10 }, { "f11", KEY_F11 }, { "f12", KEY_F12 },
    { "escape", KEY_ESC }, { "pause", KEY_PAUSE }, { "space", KEY_SPACE }, { "enter", KEY_ENTER }, { "arrowup", KEY_UP }, { "arrowdown", KEY_DOWN },
    { "arrowleft", KEY_LEFT }, { "arrowright", KEY_RIGHT }, { "home", KEY_HOME }, { "end", KEY_END },
    { "pageup", KEY_PAGEUP }, { "pagedown", KEY_PAGEDOWN }, { "insert", KEY_INSERT },
    { "minus", KEY_MINUS }, { "equal", KEY_EQUAL }, { "comma", KEY_COMMA }, { "period", KEY_DOT },
    { "slash", KEY_SLASH }, { "semicolon", KEY_SEMICOLON }, { "quote", KEY_APOSTROPHE },
    { "bracketleft", KEY_LEFTBRACE }, { "bracketright", KEY_RIGHTBRACE }, { "backslash", KEY_BACKSLASH },
    { "backquote", KEY_GRAVE }, { "numpadadd", KEY_KPPLUS }, { "numpadsubtract", KEY_KPMINUS },
    { "numpadmultiply", KEY_KPASTERISK }, { "numpaddivide", KEY_KPSLASH }, { "numpaddecimal", KEY_KPDOT },
};

/* What each key does (kind DK_NONE: nothing), by its code. */
static struct deck_look kb_does[KEY_MAX + 1];

static int kb_lock; /* the lock key's code (0: none) */

/* The code of the key set for an action; 0: none. */
static int kb_key(const char *action, const char *def)
{
    char key[48];
    snprintf(key, sizeof key, "PINDI_MIXER_KEY_%s", action);
    const char *name = cfg(key, def);
    for (size_t i = 0; i < sizeof kb_names / sizeof kb_names[0]; i++)
        if (!strcasecmp(name, kb_names[i].name))
            return kb_names[i].code;
    if (strcasecmp(name, "none"))
        LOG("mixer: %s=%s: no such key", key, name);
    return 0;
}

static void kb_bind(const char *action, const char *def, int kind, int k)
{
    int code = kb_key(action, def);
    if (code)
        kb_does[code] = (struct deck_look){ .kind = kind, .k = k };
}

static void kb_config(void)
{
    memset(kb_does, 0, sizeof kb_does);
    for (int k = 1; k <= MIX_SRC; k++) {
        char action[8], def[4];
        snprintf(action, sizeof action, "SRC%d", k);
        snprintf(def, sizeof def, "%d", k % 10);
        kb_bind(action, def, DK_SRC, k);
    }
    kb_bind("CUT", "space", DK_CUT, 0);
    kb_bind("AUTO", "t", DK_AUTO, 0);
    kb_bind("OVERLAY", "o", DK_OVERLAY, 0);
    kb_bind("BLANK", "b", DK_BLANK, 0);
    kb_bind("FREEZE", "f", DK_FREEZE, 0);
    kb_lock = kb_key("LOCK", "pause");
}

static int kb_same(int code)
{
    static const uint16_t pad[10] = { KEY_KP0, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8,
                                      KEY_KP9 };
    for (int i = 0; i < 10; i++)
        if (code == pad[i])
            return i ? KEY_1 + i - 1 : KEY_0;
    return code == KEY_KPENTER ? KEY_ENTER : code;
}

static void kb_set_lock(bool on)
{
    if (on == mix_locked())
        return;
    __atomic_store_n(&mix.locked, on, __ATOMIC_RELAXED);
    LOG("mixer: keyboard and keypad %s", on ? "locked" : "unlocked");
}

static void kb_press(int code)
{
    code = kb_same(code);
    if (kb_lock && code == kb_lock)
        kb_set_lock(!mix_locked());
    else if (!mix_locked())
        deck_press(&kb_does[code]);
}

/* The key presses waiting on fd (a key held down counts once). False: the keyboard is gone. */
static bool kb_read(int fd)
{
    struct input_event ev[32];
    ssize_t n;
    while ((n = read(fd, ev, sizeof ev)) > 0)
        for (size_t i = 0; i < (size_t)n / sizeof ev[0]; i++)
            if (ev[i].type == EV_KEY && ev[i].value == 1 && ev[i].code <= KEY_MAX)
                kb_press(ev[i].code);
    return n < 0 && (errno == EAGAIN || errno == EINTR);
}

#define KB_MAX 4
#define KB_NODES 64 /* /dev/input/event0 .. */
struct kb { int fd, node; };

/* Whether fd is a keyboard (or a number pad), and not a keypad's (deck.c reads those). */
static bool kb_is(int fd)
{
    unsigned long bits[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
    struct input_id id;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) < 0 || ioctl(fd, EVIOCGID, &id) < 0)
        return false;
#define HAS(k) (bits[(k) / (8 * sizeof(long))] >> ((k) % (8 * sizeof(long))) & 1)
    return ((HAS(KEY_1) && HAS(KEY_A)) || HAS(KEY_KP1)) && !deck_known(id.vendor, id.product);
#undef HAS
}

static void kb_scan(struct kb *kb)
{
    for (int node = 0; node < KB_NODES; node++) {
        struct kb *slot = NULL;
        bool open_already = false;
        for (int i = 0; i < KB_MAX; i++) {
            open_already |= kb[i].fd >= 0 && kb[i].node == node;
            if (kb[i].fd < 0 && !slot)
                slot = &kb[i];
        }
        if (!slot)
            return;
        char path[32], name[80] = "";
        snprintf(path, sizeof path, "/dev/input/event%d", node);
        int fd = open_already ? -1 : open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (!kb_is(fd) || ioctl(fd, EVIOCGRAB, 1)) { /* (or another program has it) */
            close(fd);
            continue;
        }
        ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
        LOG("mixer: keyboard %s on %s", name, path);
        *slot = (struct kb){ .fd = fd, .node = node };
    }
}

void *mix_keys_thread(void *arg)
{
    (void)arg;
    struct kb kb[KB_MAX];
    for (int i = 0; i < KB_MAX; i++)
        kb[i].fd = -1;
    kb_config();
    uint64_t next_scan = 0;
    while (running) {
        uint64_t now = now_ms();
        if (now >= next_scan) {
            kb_scan(kb);
            next_scan = now + 2000;
        }
        struct pollfd pf[KB_MAX];
        for (int i = 0; i < KB_MAX; i++)
            pf[i] = (struct pollfd){ .fd = kb[i].fd, .events = POLLIN }; /* (-1: passed over) */
        if (poll(pf, KB_MAX, 200) <= 0)
            continue;
        for (int i = 0; i < KB_MAX; i++)
            if (pf[i].revents && !kb_read(kb[i].fd)) {
                LOG("mixer: keyboard on /dev/input/event%d gone", kb[i].node);
                close(kb[i].fd);
                kb[i].fd = -1;
                bool any = false;
                for (int j = 0; j < KB_MAX; j++)
                    any |= kb[j].fd >= 0;
                if (!any)
                    kb_set_lock(false);
            }
    }
    for (int i = 0; i < KB_MAX; i++)
        if (kb[i].fd >= 0)
            close(kb[i].fd);
    return NULL;
}
