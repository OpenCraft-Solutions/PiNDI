/* The keypad's side screens: device statistics. */
#include "deck_side.h"
#include "deck_draw.h"
#include "device.h"
#include "mix_rx.h"

#include <dirent.h>

/* How busy the network is, in percent: of the wired ports (those with a link speed), the busiest one, in its
 * busier direction (they are full duplex), against its link speed. Over the time since the last call; -1 the first
 * time, or without a wired link. */
static int deck_net_percent(uint64_t now)
{
    static struct { char name[16]; unsigned long long rx, tx; } last[8];
    static uint64_t last_at;
    int pct = -1;
    char line[256];
    FILE *f = fopen("/proc/net/dev", "r");
    while (f && fgets(line, sizeof line, f)) {
        char *colon = strchr(line, ':');
        if (!colon)
            continue;
        *colon = 0;
        char *name = line;
        while (*name == ' ')
            name++;
        unsigned long long c[9];
        if (!strcmp(name, "lo") || strlen(name) >= sizeof last[0].name ||
            sscanf(colon + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu", &c[0], &c[1], &c[2], &c[3], &c[4],
                   &c[5], &c[6], &c[7], &c[8]) != 9)
            continue;
        int slot = -1;
        for (int i = 0; i < 8 && slot < 0; i++)
            if (!strcmp(last[i].name, name))
                slot = i;
        bool known = slot >= 0;
        for (int i = 0; i < 8 && slot < 0; i++)
            if (!*last[i].name) {
                slot = i;
                snprintf(last[i].name, sizeof last[i].name, "%s", name);
            }
        if (slot < 0)
            continue;
        char path[64];
        int speed = 0; /* Mbit/s; none (-1, or no file) on Wi-Fi and while down */
        snprintf(path, sizeof path, "/sys/class/net/%s/speed", name);
        FILE *sf = fopen(path, "r");
        if (sf) {
            if (fscanf(sf, "%d", &speed) != 1)
                speed = 0;
            fclose(sf);
        }
        if (known && speed > 0 && last_at && now > last_at && c[0] >= last[slot].rx && c[8] >= last[slot].tx) {
            unsigned long long busier = c[0] - last[slot].rx > c[8] - last[slot].tx ? c[0] - last[slot].rx
                                                                                      : c[8] - last[slot].tx;
            /* bytes over ms -> kbit/s; against speed in Mbit/s */
            int p = (int)(busier * 8 / (now - last_at) * 100 / ((unsigned long long)speed * 1000));
            if (p > pct)
                pct = p > 100 ? 100 : p;
        }
        last[slot].rx = c[0];
        last[slot].tx = c[8];
    }
    if (f)
        fclose(f);
    last_at = now;
    return pct;
}

/* Thermal zone 0 in whole degrees C, or -1. */
static int zone0_temp(void)
{
    int t = -1;
    FILE *f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (f) {
        if (fscanf(f, "%d", &t) != 1)
            t = -1;
        fclose(f);
    }
    return t >= 0 ? (t + 500) / 1000 : -1;
}

/* The CPU temperature in whole degrees C, or -1. A Pi: thermal zone 0. A PC: the hottest sensor of the CPU's hwmon
 * driver (Intel coretemp, AMD k10temp or zenpower), as its zone 0 is often something else (ACPI, Wi-Fi), or
 * missing; zone 0 only without such a driver. */
static int cpu_temp(void)
{
    static int pi = -1;
    if (pi < 0)
        pi = on_pi();
    if (pi)
        return zone0_temp();
    int t = -1;
    FILE *f;
    DIR *d = opendir("/sys/class/hwmon");
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char path[300], name[32] = "";
        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof path, "/sys/class/hwmon/%s/name", e->d_name);
        if (!(f = fopen(path, "r")))
            continue;
        if (!fgets(name, sizeof name, f))
            name[0] = 0;
        fclose(f);
        name[strcspn(name, "\n")] = 0;
        if (strcmp(name, "coretemp") && strcmp(name, "k10temp") && strcmp(name, "zenpower"))
            continue;
        for (int i = 1; i <= 64; i++) {
            int v;
            snprintf(path, sizeof path, "/sys/class/hwmon/%s/temp%d_input", e->d_name, i);
            if (!(f = fopen(path, "r")))
                continue;
            if (fscanf(f, "%d", &v) == 1 && v >= 0 && (v + 500) / 1000 > t)
                t = (v + 500) / 1000;
            fclose(f);
        }
        break;
    }
    if (d)
        closedir(d);
    return t >= 0 ? t : zone0_temp();
}

/* side[0]: CPU; side[1]: temperature and memory; side[2]: the network (deck_net_percent). From /proc and /sys; CPU
 * and network are over the time since the last call. */
void deck_side_stats(struct deck_side side[DECK_SIDE_STATS], uint64_t now)
{
    static unsigned long long c_busy, c_all;
    memset(side, 0, sizeof(struct deck_side) * DECK_SIDE_STATS);
    /* CPU: the busy share of all time. */
    unsigned long long v[8] = { 0 }, busy = 0, all = 0;
    FILE *f = fopen("/proc/stat", "r");
    if (f && fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
                    &v[6], &v[7]) == 8) {
        for (int i = 0; i < 8; i++)
            all += v[i];
        busy = all - v[3] - v[4]; /* not idle, not waiting for I/O */
    }
    if (f)
        fclose(f);
    int cpu = all > c_all && c_all ? (int)((busy - c_busy) * 100 / (all - c_all)) : -1;
    c_busy = busy;
    c_all = all;
    int temp = cpu_temp();
    /* Memory in use: all but what is available. */
    long total = 0, avail = 0;
    char line[256];
    f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof line, f)) {
        sscanf(line, "MemTotal: %ld", &total);
        sscanf(line, "MemAvailable: %ld", &avail);
    }
    if (f)
        fclose(f);
    int mem = total > 0 ? (int)((total - avail) * 100 / total) : -1;
    int net = deck_net_percent(now);

    snprintf(side[0].title, sizeof side[0].title, "CPU");
    if (cpu >= 0)
        snprintf(side[0].value, sizeof side[0].value, "%d%%", cpu);
    side[0].level = cpu >= 95 ? 2 : cpu >= 85 ? 1 : 0;
    side[0].bar = cpu;
    if (mix_is_behind()) { /* the preview and the multiview slowed down */
        snprintf(side[0].sub, sizeof side[0].sub, "BEHIND");
        side[0].level = 2;
    }
    snprintf(side[1].title, sizeof side[1].title, "TEMP");
    if (temp >= 0)
        snprintf(side[1].value, sizeof side[1].value, "%d°C", temp);
    if (mem >= 0)
        snprintf(side[1].sub, sizeof side[1].sub, "RAM %d%%", mem);
    int lt = temp >= 80 ? 2 : temp >= 70 ? 1 : 0, lm = mem >= 93 ? 2 : mem >= 85 ? 1 : 0;
    side[1].level = lt > lm ? lt : lm;
    side[1].bar = -1;
    snprintf(side[2].title, sizeof side[2].title, "NET");
    if (net >= 0)
        snprintf(side[2].value, sizeof side[2].value, "%d%%", net);
    side[2].level = net >= 85 ? 2 : net >= 70 ? 1 : 0;
    side[2].bar = net;
}

/* Draw side screen t, n x n. */
void deck_draw_side(FT_Face f, uint32_t *px, int n, const struct deck_side *t)
{
    static const uint32_t bg[3] = { 0x10161c, 0x6a4a00, 0x7a1410 };
    deck_fill(px, n, 0, 0, n, n, bg[t->level < 0 || t->level > 2 ? 0 : t->level]);
    if (!f)
        return;
    deck_line(f, px, n, t->title, DS(14), DS(2), n - DS(2), DS(13), 0x8a9aa8);
    deck_label(f, px, n, *t->value ? t->value : "-", DS(28), DS(3), n - DS(3), DS(44), 0xffffff);
    if (*t->sub)
        deck_line(f, px, n, t->sub, DS(14), DS(2), n - DS(2), DS(73), 0xd0d8e0);
    if (t->bar >= 0) {
        int w = (n - 2 * DS(7)) * (t->bar > 100 ? 100 : t->bar) / 100;
        deck_fill(px, n, DS(7), n - DS(16), n - DS(7), n - DS(9), 0x2a3644);
        deck_fill(px, n, DS(7), n - DS(16), DS(7) + w, n - DS(9),
                  t->level == 2 ? 0xff5040 : t->level == 1 ? 0xffc040 : 0x2bb3a3);
    }
}
