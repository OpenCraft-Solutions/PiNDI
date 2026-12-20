/* SRT URLs. */
#include "srt_url.h"

static int hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "srt://[host]:port[?key=value&...]": no host (or "@", "0.0.0.0") listens, a host is called; mode=listener
 * or caller says so explicitly. Values may be %-encoded. Other keys (ffmpeg has many) are ignored. */
bool srt_parse(const char *s, struct srt_url *u, const char **err)
{
    memset(u, 0, sizeof *u);
    u->latency = -1;
    *err = "not an srt:// address";
    if (strncasecmp(s, "srt://", 6))
        return false;
    s += 6;
    if (*s == '@')
        s++;
    const char *q = strchr(s, '?');
    size_t hl = q ? (size_t)(q - s) : strlen(s);
    const char *colon = memrchr(s, ':', hl);
    *err = "no port (srt://host:port, or srt://:port to listen)";
    if (!colon || (size_t)(colon - s) >= sizeof u->host)
        return false;
    memcpy(u->host, s, (size_t)(colon - s));
    u->host[colon - s] = 0;
    char *end;
    long port = strtol(colon + 1, &end, 10);
    if (end != s + hl || port < 1 || port > 65535)
        return false;
    u->port = (int)port;
    u->listen = !*u->host || !strcmp(u->host, "0.0.0.0");
    for (const char *p = q ? q + 1 : NULL; p && *p;) {
        const char *amp = strchr(p, '&'), *eq = strchr(p, '=');
        size_t kl = (size_t)((amp ? amp : p + strlen(p)) - p);
        char key[24], val[160];
        size_t vn = 0;
        if (eq && eq < p + kl && (size_t)(eq - p) < sizeof key) {
            memcpy(key, p, (size_t)(eq - p));
            key[eq - p] = 0;
            for (const char *v = eq + 1; v < p + kl && vn + 1 < sizeof val; v++) {
                if (*v == '%' && v + 2 < p + kl + 1 && hexval(v[1]) >= 0 && hexval(v[2]) >= 0) {
                    val[vn++] = (char)(hexval(v[1]) * 16 + hexval(v[2]));
                    v += 2;
                } else {
                    val[vn++] = *v;
                }
            }
            val[vn] = 0;
            if (!strcasecmp(key, "passphrase")) {
                *err = "the passphrase must be 10 to 79 characters";
                if (vn < 10 || vn > 79)
                    return false;
                memcpy(u->passphrase, val, vn + 1);
            } else if (!strcasecmp(key, "latency")) {
                long l = strtol(val, &end, 10);
                *err = "the latency must be 20 to 8000 ms";
                if (*end || l < 20 || l > 8000)
                    return false;
                u->latency = (int)l;
            } else if (!strcasecmp(key, "streamid")) {
                snprintf(u->streamid, sizeof u->streamid, "%.127s", val);
            } else if (!strcasecmp(key, "mode")) {
                *err = "mode must be listener or caller";
                if (strcasecmp(val, "listener") && strcasecmp(val, "caller"))
                    return false;
                u->listen = !strcasecmp(val, "listener");
            }
        }
        p = amp ? amp + 1 : NULL;
    }
    *err = "a caller needs the receiver's address (srt://host:port)";
    if (!u->listen && !*u->host)
        return false;
    return true;
}
