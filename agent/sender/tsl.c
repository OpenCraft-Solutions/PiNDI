/* TSL UMD, the industry's tally protocol: its messages. Written from "TSL UMD Protocol" (TSL Products, 19/09/09,
 * https://tslproducts.com/wp-content/uploads/TSL-UMD-protocol.pdf), which describes three versions:
 *
 * V3.1  18 bytes: 0x80 + address (0-126), control (bits 0-3: tallies 1-4, bit 6: a command), 16 characters.
 *       Only the first byte has its top bit set. It doesn't say what tally 1 and 2 stand for: switchers differ.
 * V4.0  The same, then a checksum, a byte count (bits 0-3) and that many bytes; the first has the left display's
 *       colours: 2 bits each for the right lamp, the text and the left lamp.
 * V5.0  Little-endian: byte count (16 bits), version (8), flags (8), screen (16), then for every display its
 *       address (16), control (16: the colours as in V4.0, bit 15: control data), text length (16) and text. Over
 *       TCP it starts with DLE STX, and a DLE inside is sent twice.
 *
 * Colours: 0 off, 1 red (program), 2 green (preview), 3 amber (both: shown as program). The sender's version is
 * told from the message. The names and the brightness aren't used; V5.0's screen isn't looked at. */
#include "tsl.h"
#include "tally.h"

#define DLE 0xfe
#define STX 0x02
#define V31_LEN 18

static unsigned le16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }

/* The three lamps of a display: program if one is red or amber, preview if one is green. */
static int lamps(unsigned v)
{
    unsigned any = (v | v >> 2 | v >> 4) & 3;
    return any & 1 ? TALLY_PROGRAM : any ? TALLY_PREVIEW : TALLY_NONE;
}

/* Length of the V3.1 or V4.0 message p starts with, n bytes of which are there. */
static size_t v31_len(const uint8_t *p, size_t n)
{
    if (n < V31_LEN + 2 || (p[V31_LEN] & 0x80) || (p[V31_LEN + 1] & 0x80))
        return V31_LEN;
    return V31_LEN + 2 + (p[V31_LEN + 1] & 15);
}

static void v31_message(struct tsl *t, const uint8_t *p, size_t n)
{
    int address = p[0] - 0x80, tally;
    if (n < V31_LEN || (p[1] & 0x40))
        return;
    if (n > V31_LEN + 2 && v31_len(p, n) <= n && !(p[V31_LEN + 1] & 0x70)) {
        tally = lamps(p[V31_LEN + 2]);
    } else {
        unsigned program = t->v31_program == 1 ? 1 : 2;
        tally = p[1] & program ? TALLY_PROGRAM : p[1] & (3 - program) ? TALLY_PREVIEW : TALLY_NONE;
    }
    t->fn(t->ctx, address, tally);
}

/* The stream's V3.1 or V4.0 message, once for what is there of it: an old one repeated could undo a newer one. */
static void v31_told(struct tsl *t)
{
    if (t->n > t->told)
        v31_message(t, t->buf, t->n);
    t->told = t->n;
}

/* p: a whole packet, from its byte count on. */
static void v5_packet(struct tsl *t, const uint8_t *p, size_t n)
{
    if (n < 6 || (p[3] & 2)) /* screen control: not defined yet */
        return;
    for (size_t i = 6; i + 6 <= n;) {
        unsigned address = le16(p + i), control = le16(p + i + 2);
        if (control & 0x8000) /* control data: not defined yet, so neither is its length */
            return;
        t->fn(t->ctx, (int)address, lamps(control));
        i += 6 + le16(p + i + 4);
    }
}

static void v5_byte(struct tsl *t, uint8_t c)
{
    if (t->n == sizeof t->buf) {
        t->in = TSL_IDLE;
        return;
    }
    t->buf[t->n++] = c;
    if (t->n >= 2 && t->n == le16(t->buf) + 2u) {
        v5_packet(t, t->buf, t->n);
        t->in = TSL_IDLE;
    }
}

/* Bytes of a connection, in pieces of any size. */
void tsl_stream(struct tsl *t, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        bool text = t->in == TSL_V31 && t->n >= 2 && t->n < V31_LEN; /* some send names that aren't ASCII */
        if (t->dle) {
            t->dle = false;
            if (c == STX) {
                t->in = TSL_V5;
                t->n = 0;
                continue;
            }
            if (t->in == TSL_V5) {
                if (c == DLE)
                    v5_byte(t, c);
                else
                    t->in = TSL_IDLE; /* not V5.0's wrapping: the next DLE STX starts again */
                continue;
            }
            t->buf[0] = DLE; /* V3.1, address 126 */
            t->n = 1;
            t->told = 0;
            t->in = TSL_V31;
        }
        if (c == DLE && !text) {
            if (t->in == TSL_V31)
                v31_told(t);
            if (t->in != TSL_V5)
                t->in = TSL_IDLE;
            t->dle = true;
        } else if (t->in == TSL_V5) {
            v5_byte(t, c);
        } else if (c >= 0x80 && !text) {
            if (t->in == TSL_V31)
                v31_told(t);
            t->in = TSL_V31;
            t->buf[0] = c;
            t->n = 1;
            t->told = 0;
        } else if (t->in == TSL_V31 && t->n < V31_LEN + 2 + 15) {
            t->buf[t->n++] = c;
        }
    }
    /* The last one may be V4.0's with more to come (then it is told again), but nothing says so: not waited for. */
    if (t->in == TSL_V31 && (t->n == V31_LEN || (t->n > V31_LEN + 2 && v31_len(t->buf, t->n) == t->n)))
        v31_told(t);
}

void tsl_datagram(struct tsl *t, const uint8_t *p, size_t n)
{
    if (n >= 6 && le16(p) + 2u == n) {
        v5_packet(t, p, n);
        return;
    }
    t->in = TSL_IDLE; /* nothing carries over from the datagram before */
    t->dle = false;
    t->n = 0;
    if (n > 2 && p[0] == DLE && p[1] == STX && (n != V31_LEN || p[2] < 0x20)) { /* V5.0 wrapped as for TCP: some do */
        tsl_stream(t, p, n);
        return;
    }
    while (n >= V31_LEN && p[0] >= 0x80) {
        size_t len = v31_len(p, n);
        if (len > n)
            len = V31_LEN;
        v31_message(t, p, len);
        p += len;
        n -= len;
    }
}
