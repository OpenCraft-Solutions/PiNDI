/* The NDI evaluation build's message, watched for in the library's output. */
#include "eval_watch.h"

#define NDI_EVAL_MSG "designed for development use and will run on a stream for 30 minutes"

static int output_fd = -1; /* the original stderr (the journal) */

static void *output_thread(void *arg)
{
    int fd = (int)(intptr_t)arg, out = output_fd;
    char line[4096];
    size_t n = 0;
    for (;;) {
        ssize_t r = read(fd, line + n, sizeof line - 1 - n);
        if (r <= 0)
            break;
        n += (size_t)r;
        line[n] = 0;
        if (!ndi_eval_over && strstr(line, NDI_EVAL_MSG))
            ndi_eval_over = 1;
        char *nl = strrchr(line, '\n');
        size_t keep = nl ? (size_t)(line + n - (nl + 1)) : (n == sizeof line - 1 ? 0 : n);
        if (write(out, line, n - keep) < 0) { }
        memmove(line, line + n - keep, keep);
        n = keep;
    }
    return NULL;
}

/* Our stdout and stderr (the journal) through a pipe, to notice the NDI library's evaluation message. */
void watch_output(void)
{
    int p[2];
    pthread_t t;
    int saved = dup(STDERR_FILENO);
    if (saved < 0 || pipe(p))
        return;
    fflush(stdout);
    output_fd = saved; /* output_thread writes the lines on to the original stderr */
    if (dup2(p[1], STDOUT_FILENO) < 0 || dup2(p[1], STDERR_FILENO) < 0 ||
        pthread_create(&t, NULL, output_thread, (void *)(intptr_t)p[0])) {
        dup2(saved, STDOUT_FILENO);
        dup2(saved, STDERR_FILENO);
        return;
    }
    pthread_detach(t);
    close(p[1]);
}
