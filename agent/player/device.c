/* This device's serial number and IP address; atomic file writes. */
#include "device.h"

/* ------------------------------------------------------------------ device info */

char serial[64];

void read_serial(char *out, size_t n)
{
    FILE *f = fopen("/sys/firmware/devicetree/base/serial-number", "rb");
    size_t len = 0;
    out[0] = 0;
    if (f) {
        len = fread(out, 1, n - 1, f);
        fclose(f);
    }
    out[len] = 0;
    /* Strip NULs / whitespace. */
    size_t j = 0;
    for (size_t i = 0; i < len; i++)
        if (isalnum((unsigned char)out[i]))
            out[j++] = out[i];
    out[j] = 0;

    if (!out[0]) {
        char line[256];
        f = fopen("/proc/cpuinfo", "r");
        while (f && fgets(line, sizeof line, f))
            if (sscanf(line, "Serial : %63s", out) == 1 || sscanf(line, "Serial\t: %63s", out) == 1)
                break;
        if (f)
            fclose(f);
    }
    if (!out[0] && (f = fopen(PC_SERIAL_FILE, "r"))) {
        if (fscanf(f, "%63s", out) != 1)
            out[0] = 0;
        fclose(f);
    }
    if (!out[0])
        snprintf(out, n, "unknown");
}

bool on_pi(void)
{
    char m[128] = "";
    FILE *f = fopen("/proc/device-tree/model", "r");
    if (f) {
        if (!fgets(m, sizeof m, f))
            m[0] = 0;
        fclose(f);
    }
    return !strncmp(m, "Raspberry Pi", 12) || strstr(m, "Compute Module");
}

void read_ip(char *out, size_t n)
{
    struct ifaddrs *ifa, *p;
    int best = 0;
    snprintf(out, n, "no network");
    if (getifaddrs(&ifa))
        return;
    for (p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET)
            continue;
        if ((p->ifa_flags & IFF_LOOPBACK) || !(p->ifa_flags & IFF_UP))
            continue;
        /* Wired first: eth0 on a Pi, enp1s0 and the like on a PC. */
        int score = !strncmp(p->ifa_name, "eth", 3) || !strncmp(p->ifa_name, "en", 2) ? 2 : 1;
        if (score > best) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, out, n);
            best = score;
        }
    }
    freeifaddrs(ifa);
}

void write_file_atomic(const char *path, const char *data)
{
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fputs(data, f);
    fclose(f);
    rename(tmp, path);
}
