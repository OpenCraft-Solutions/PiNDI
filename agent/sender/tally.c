/* An input's tally, and its light: an RGB LED on GPIO pins.
 *
 * PINDI_IN<n>_LED_RED, _LED_GREEN, _LED_BLUE are the GPIO numbers of the LED's legs (empty: not wired), each through
 * a resistor. PINDI_IN<n>_LED_COMMON=anode: the LED's common leg is on 3.3 V, not on ground.
 *   red    on program (a switcher, or the PiNDI mixer, has this input on air)
 *   green  on preview
 *   blue   no picture from the capture device
 *   off    ready, not in use
 * At the start red, green and blue light up in turn: shows that the LED is wired as it is set up.
 *
 * The tally comes over NDI, whose library wakes the thread when it changes, and from a switcher that sends TSL UMD
 * (tally_net.c), also for RTP and SRT, which carry none. The light follows at once.
 * The pins are driven through the kernel's GPIO character device. */
#include "tally.h"
#include "input.h"
#include "local_feed.h"

#include <linux/gpio.h>

#define NO_PICTURE_MS 2000

static const char *const colours[LED_COLOURS] = { "red", "green", "blue" };

void tally_settings(struct input *in)
{
    static const char *const keys[LED_COLOURS] = { "LED_RED", "LED_GREEN", "LED_BLUE" };
    for (int c = 0; c < LED_COLOURS; c++) {
        const char *v = icfg(in->n, keys[c], "");
        char *end;
        long pin = strtol(v, &end, 10);
        in->led_pin[c] = *v && !*end && pin >= 0 && pin <= 27 ? (int)pin : -1;
        in->led_fd[c] = -1;
    }
    in->led_shown = -1;
    in->led_anode = !strcasecmp(icfg(in->n, "LED_COMMON", "cathode"), "anode");
    const char *a = icfg(in->n, "TALLY", "");
    char *end;
    long address = strtol(a, &end, 10);
    in->tally_address = *a && !*end && address >= 0 && address < 0xffff ? (int)address : -1;
    pthread_mutex_init(&in->tally_lock, NULL);
}

void tally_problem(struct input *in, const char *why)
{
    LOG("input %d: tally: %s", in->n, why);
    pthread_mutex_lock(&in->lock);
    snprintf(in->tally_why, sizeof in->tally_why, "%s", why);
    pthread_mutex_unlock(&in->lock);
}

/* The GPIO chip with the Pi's header pins, found by its name: its number depends on the model and the kernel. */
static int led_chip(struct input *in)
{
    static const char *const names[] = { "pinctrl-bcm2835", "pinctrl-bcm2711", "pinctrl-rp1" };
    bool denied = false;
    for (int i = 0; i < 32; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/gpiochip%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            denied |= errno == EACCES || errno == EPERM;
            continue;
        }
        struct gpiochip_info info = { 0 };
        if (!ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info))
            for (size_t k = 0; k < sizeof names / sizeof *names; k++)
                if (!strcmp(info.label, names[k]))
                    return fd;
        close(fd);
    }
    tally_problem(in, denied ? "light: no permission to use the GPIO pins" : "light: this device has no GPIO pins");
    return -1;
}

static void led_open(struct input *in)
{
    if (in->led_pin[LED_RED] < 0 && in->led_pin[LED_GREEN] < 0 && in->led_pin[LED_BLUE] < 0)
        return;
    int chip = led_chip(in);
    if (chip < 0)
        return;
    for (int c = 0; c < LED_COLOURS; c++) {
        if (in->led_pin[c] < 0)
            continue;
        struct gpio_v2_line_request rq = { .num_lines = 1 };
        rq.offsets[0] = in->led_pin[c];
        rq.config.flags = GPIO_V2_LINE_FLAG_OUTPUT | (in->led_anode ? GPIO_V2_LINE_FLAG_ACTIVE_LOW : 0);
        rq.config.num_attrs = 1; /* starts off: "active" is lit, also with a common anode */
        rq.config.attrs[0].mask = 1;
        rq.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        rq.config.attrs[0].attr.values = 0;
        snprintf(rq.consumer, sizeof rq.consumer, "pindi tally %d", in->n);
        if (ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &rq) || rq.fd < 0) {
            char why[96];
            snprintf(why, sizeof why, "light: GPIO %d (%s): %s", in->led_pin[c], colours[c],
                     errno == EBUSY ? "something else uses this pin" : strerror(errno));
            tally_problem(in, why);
            continue;
        }
        in->led_fd[c] = rq.fd;
        LOG("input %d: tally light: %s on GPIO %d", in->n, colours[c], in->led_pin[c]);
    }
    close(chip);
}

/* One colour lit, or none (-1). */
static void led_show(struct input *in, int colour)
{
    for (int pass = 0; pass < 2; pass++) /* the old one off first: never two colours mixed */
        for (int c = 0; c < LED_COLOURS; c++) {
            if (in->led_fd[c] < 0 || (c == colour) != pass)
                continue;
            struct gpio_v2_line_values v = { .bits = pass, .mask = 1 };
            ioctl(in->led_fd[c], GPIO_V2_LINE_SET_VALUES_IOCTL, &v);
        }
    in->led_shown = colour;
}

static int led_colour(int tally, bool picture)
{
    return tally == TALLY_PROGRAM ? LED_RED : tally == TALLY_PREVIEW ? LED_GREEN : picture ? -1 : LED_BLUE;
}

static void led_test(struct input *in)
{
    for (int c = 0; c < LED_COLOURS && running; c++) {
        if (in->led_fd[c] < 0)
            continue;
        led_show(in, c);
        usleep(400000);
    }
    led_show(in, -1);
}

/* What one source says of this input; on air if any does. The light follows at once. */
void tally_set(struct input *in, int source, int tally)
{
    pthread_mutex_lock(&in->tally_lock);
    in->tally_said[source] = tally;
    int all = TALLY_NONE;
    for (int i = 0; i < TALLY_SOURCES; i++)
        if (in->tally_said[i] > all)
            all = in->tally_said[i];
    STORE(in->tally, all);
    if (in->tally_start) {
        uint64_t frame = LOAD(in->frame_ms);
        if (frame < in->tally_start) /* none yet: the device gets a moment to start */
            frame = in->tally_start;
        int colour = led_colour(all, now_ms() < frame + NO_PICTURE_MS);
        if (colour != in->led_shown)
            led_show(in, colour);
    }
    pthread_mutex_unlock(&in->tally_lock);
}

static void tally_ready(struct input *in, uint64_t since)
{
    pthread_mutex_lock(&in->tally_lock);
    in->tally_start = since;
    pthread_mutex_unlock(&in->tally_lock);
}

/* The light's thread, and the one that waits for NDI's tally. */
void *tally_thread(void *arg)
{
    struct input *in = arg;
    NDIlib_tally_t t = { 0 };
    led_open(in);
    led_test(in);
    tally_ready(in, now_ms());
    while (running) {
        uint64_t t0 = now_ms();
        int tally = TALLY_NONE;
        if (in->send) { /* waits for a change, up to 250 ms (then: is there still a picture, is it time to stop) */
            ndi->send_get_tally(in->send, &t, 250);
            if (ndi->send_get_no_connections(in->send, 0) > 0)
                tally = t.on_program ? TALLY_PROGRAM : t.on_preview ? TALLY_PREVIEW : TALLY_NONE;
        }
        tally_set(in, TALLY_FROM_NDI, tally);
        if (now_ms() - t0 < 10) /* it didn't wait */
            usleep(in->send ? 10000 : 250000);
    }
    tally_ready(in, 0);
    led_show(in, -1);
    for (int c = 0; c < LED_COLOURS; c++)
        if (in->led_fd[c] >= 0)
            close(in->led_fd[c]);
    return NULL;
}
