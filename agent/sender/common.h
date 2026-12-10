/* Shared by every part of the sender: logging, settings, the clock, the NDI library. */
#ifndef SENDER_COMMON_H
#define SENDER_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <Processing.NDI.Lib.h>
#include <Processing.NDI.DynamicLoad.h>

#define LOG(...) do { printf(__VA_ARGS__); putchar('\n'); } while (0)
#define MAX_IN 8
#define NCAP 4
#define RUN_DIR "/run/pindi"
#define WEB_RUN "/run/pindi-web" /* preview requests from the web front end */
#define THUMB_W 384              /* preview width, as pindi-player's */
#define AUDIO_RATE 48000

extern const NDIlib_v6 *ndi;
extern volatile sig_atomic_t running;
extern volatile sig_atomic_t ndi_eval_over;

void on_signal(int sig);

extern char serial[64];

uint64_t now_ms(void);
uint64_t now_us(void);
const char *icfg(int n, const char *key, const char *def);

#endif
