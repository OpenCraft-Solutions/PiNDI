/* Shared by every part of the player: logging, settings, the clock, the NDI library. */
#ifndef PLAYER_COMMON_H
#define PLAYER_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <Processing.NDI.Lib.h>
#include <Processing.NDI.DynamicLoad.h>

#define LOG(...) do { printf(__VA_ARGS__); putchar('\n'); } while (0)

/* Text height cap: 16pt at 96 dpi. */
#define FONT_PT_PX 21
#define MAX_OUT 4
#define NBUF 8 /* per output; outputs showing its source hold some of them (decode once) */
#define NBUF_SW 5 /* the same, on a screen drawn in software (soft_scanout.c): copied to the screen when shown */
#define RUN_DIR "/run/pindi"     /* status, previews (this program and pindi-sender write here) */
#define CTL_DIR "/run/pindi-ctl" /* live switches, Identify: written by the web interface only (root) */
#define CEC_REMOTE_FILE "/etc/pindi/cec-remote.v1" /* the remote's button mappings, written by the web UI */
enum { HOLD_NONE, HOLD_BLANK, HOLD_SPLASH }; /* the remote's Blank and Splash: video held back */
#define WEB_RUN "/run/pindi-web" /* preview requests from the web front end */

extern const NDIlib_v6 *ndi;
extern bool hx_decode;
extern void (*ndi_request_keyframe)(NDIlib_recv_instance_t);
extern volatile sig_atomic_t running;

void on_signal(int sig);
uint64_t now_ms(void);
bool rate_ready(uint64_t due, uint64_t now, int fps);
void rate_take(uint64_t *due, uint64_t now, int fps);
bool rate_due(uint64_t *due, uint64_t now, int fps);
const char *cfg(const char *key, const char *def);
const char *ocfg(int n, const char *key, const char *def);

#endif
