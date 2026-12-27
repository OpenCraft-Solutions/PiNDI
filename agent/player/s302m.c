/* SMPTE 302M (AES3) sound in transport streams. */
#include "s302m.h"
#include "rtp_net.h"

static uint8_t rev8(uint8_t b)
{
    b = (uint8_t)((b & 0xf0) >> 4 | (b & 0x0f) << 4);
    b = (uint8_t)((b & 0xcc) >> 2 | (b & 0x33) << 2);
    return (uint8_t)((b & 0xaa) >> 1 | (b & 0x55) << 1);
}

/* SMPTE 302M (AES3 in a transport stream: 2 to 8 channels of 16, 20 or 24 bits, bit-reversed) to planar
 * float, cap frames per channel: the frames decoded, *ch the channels. */
int s302m_decode(const uint8_t *p, size_t n, float *out, size_t cap, int *ch)
{
    if (n < 4)
        return 0;
    uint32_t h = get32(p);
    size_t size = h >> 16;
    int c = (int)(h >> 14 & 3) * 2 + 2, bits = (int)(h >> 4 & 3) * 4 + 16;
    if (size + 4 > n || bits > 24)
        return 0;
    size_t block = bits == 16 ? 5 : bits == 20 ? 6 : 7, pairs = (size_t)c / 2; /* bytes per channel pair */
    size_t frames = size / (block * pairs);
    if (frames > cap)
        frames = cap;
    p += 4;
    for (size_t f = 0; f < frames; f++)
        for (size_t k = 0; k < pairs; k++, p += block) {
            uint32_t a, b; /* left-aligned in 32 bits */
            if (bits == 16) {
                a = (uint32_t)(rev8(p[1]) << 8 | rev8(p[0])) << 16;
                b = (uint32_t)(rev8(p[4] & 0xf0) << 12 | rev8(p[3]) << 4 | rev8(p[2]) >> 4) << 16;
            } else if (bits == 20) {
                a = (uint32_t)rev8(p[2] & 0xf0) << 28 | (uint32_t)rev8(p[1]) << 20 | (uint32_t)rev8(p[0]) << 12;
                b = (uint32_t)rev8(p[5] & 0xf0) << 28 | (uint32_t)rev8(p[4]) << 20 | (uint32_t)rev8(p[3]) << 12;
            } else {
                a = (uint32_t)rev8(p[2]) << 24 | (uint32_t)rev8(p[1]) << 16 | (uint32_t)rev8(p[0]) << 8;
                b = (uint32_t)rev8(p[6] & 0xf0) << 28 | (uint32_t)rev8(p[5]) << 20 | (uint32_t)rev8(p[4]) << 12 |
                    (uint32_t)rev8(p[3] & 0x0f) << 4;
            }
            out[k * 2 * cap + f] = (float)(int32_t)a / 2147483648.0f;
            out[(k * 2 + 1) * cap + f] = (float)(int32_t)b / 2147483648.0f;
        }
    *ch = c;
    return (int)frames;
}
