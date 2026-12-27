/* Driver: Mirabox StreamDock 293. */
#include "deck_mirabox.h"
#include "deck.h"

/* ---- driver: Mirabox "StreamDock" 293 family, 15 keys (sold as Streonor, Ajazz AKP153E, ...; USB 1500:3005)
 *
 * Output reports are 1024 bytes (after report ID 0): "CRT\0\0" and a command. DIS wakes it, LIG\0\0<percent> sets
 * the brightness, CLE\0\0\0<key or 0xff> clears, STP shows what was sent, CONNECT is the keep-alive (else it goes
 * back to its own pictures after a while). A picture: "BAT\0\0" <length, 2 bytes> <key>, then the JPEG in 1024-byte
 * pieces; keys take 95x95, the side screens 82x82, both turned a quarter left. A key press is an input report
 * "ACK\0\0OK\0\0" <key> <1: down, 0: up>. Its key numbers run in columns from the right, the side screens after:
 *     13 10  7  4  1 | 16
 *     14 11  8  5  2 | 17
 *     15 12  9  6  3 | 18 */

#define MB_PK 1024

static bool mb_send(struct deck *d, const uint8_t *data, size_t len)
{
    uint8_t pk[MB_PK + 1] = { 0 }; /* report ID 0, then the report */
    memcpy(pk + 1, data, len > MB_PK ? MB_PK : len);
    return write(d->fd, pk, sizeof pk) == (ssize_t)sizeof pk;
}

/* "CRT\0\0" and command c (n bytes). */
static bool mb_cmd(struct deck *d, const char *c, size_t n)
{
    uint8_t b[32] = { 'C', 'R', 'T', 0, 0 };
    memcpy(b + 5, c, n);
    return mb_send(d, b, 5 + n);
}

/* The device's number of a slot (see above). */
static int mb_key_id(int slot)
{
    return slot < 15 ? 13 - 3 * (slot % 5) + slot / 5 : 16 + (slot - 15);
}

bool mb_init(struct deck *d)
{
    return mb_cmd(d, "DIS", 3) && mb_cmd(d, "LIG\0\0\x46", 6) /* 70 % */ && mb_cmd(d, "CLE\0\0\0\xff", 7) &&
           mb_cmd(d, "STP", 3);
}

bool mb_image(struct deck *d, int slot, const uint32_t *px, int n)
{
    static uint8_t rgb[DECK_MAX_PX * DECK_MAX_PX * 3];
    for (int y = 0; y < n; y++) /* a quarter turn left */
        for (int x = 0; x < n; x++) {
            uint32_t p = px[x * n + (n - 1 - y)];
            uint8_t *o = rgb + (y * n + x) * 3;
            o[0] = p >> 16;
            o[1] = p >> 8;
            o[2] = p;
        }
    unsigned long len = 0;
    unsigned char *jpg = deck_jpeg(rgb, n, n, &len);
    bool ok = jpg && len > 0 && len < 65536;
    uint8_t hd[] = { 'C', 'R', 'T', 0, 0, 'B', 'A', 'T', 0, 0, (uint8_t)(len >> 8), (uint8_t)len,
                     (uint8_t)mb_key_id(slot) };
    ok = ok && mb_send(d, hd, sizeof hd);
    for (unsigned long i = 0; ok && i < len; i += MB_PK)
        ok = mb_send(d, jpg + i, len - i < MB_PK ? len - i : MB_PK);
    free(jpg);
    return ok;
}

bool mb_commit(struct deck *d)
{
    return mb_cmd(d, "STP", 3);
}

bool mb_keepalive(struct deck *d)
{
    return mb_cmd(d, "CONNECT", 7);
}

int mb_key(struct deck *d, const uint8_t *in, size_t n, bool *down)
{
    (void)d;
    if (n < 11 || memcmp(in, "ACK\0\0OK\0\0", 9))
        return -1;
    *down = in[10] == 1;
    for (int slot = 0; slot < 18; slot++)
        if (mb_key_id(slot) == in[9])
            return slot;
    return -1;
}

void mb_close(struct deck *d)
{
    mb_cmd(d, "CLE\0\0\0\xff", 7);
    mb_cmd(d, "STP", 3);
}
