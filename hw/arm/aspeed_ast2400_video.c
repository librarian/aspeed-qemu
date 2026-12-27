/*
 * AST2400 lab video encoder for Supermicro iKVM
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Emit full ASPEED frames using baseline JPEG blocks. The stream uses
 * four-bit block headers and little-endian 32-bit words, with no JPEG
 * file header, restart markers or byte stuffing. Keep luma detail for
 * text. Chroma uses one average per MCU. No differential or HQ coding.
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "aspeed_ast2400_video.h"

typedef struct VideoBits {
    uint8_t *data;
    unsigned len;
    uint64_t bits;
    unsigned count;
    int prev[3];
    uint16_t code[256];
    uint8_t size[256];
    int quant[64];
} VideoBits;

/* ITU-T T.81 Annex K, example luminance AC Huffman table. */
static void init_codes(VideoBits *b)
{
    static const uint8_t counts[] = {
        0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125,
    };
    static const uint8_t symbols[] = {
        0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31,
        0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32,
        0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52,
        0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16,
        0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a,
        0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45,
        0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57,
        0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
        0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
        0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94,
        0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
        0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
        0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
        0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8,
        0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8,
        0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
        0xf9, 0xfa,
    };
    unsigned code = 0, pos = 0;

    for (unsigned i = 0; i < ARRAY_SIZE(counts); i++) {
        for (int j = 0; j < counts[i]; j++) {
            uint8_t sym = symbols[pos++];

            b->code[sym] = code++;
            b->size[sym] = i + 1;
        }
        code <<= 1;
    }
}

static void put_bits(VideoBits *b, unsigned n, unsigned val)
{
    b->bits = (b->bits << n) | (val & ((1U << n) - 1));
    b->count += n;
    if (b->count >= 32) {
        b->count -= 32;
        if (b->len < VE_MAX_STREAM) {
            stl_le_p(b->data + b->len, b->bits >> b->count);
            b->len += 4;
        }
    }
}

static unsigned magnitude(int value)
{
    unsigned n = 0;

    for (unsigned v = abs(value); v; v >>= 1) {
        n++;
    }
    return n;
}

/* T.81 Annex K DC codes, independently predicted for Y, Cb and Cr. */
static void put_dc(VideoBits *b, int comp, int dc)
{
    int delta = dc - b->prev[comp];
    unsigned n = magnitude(delta);

    b->prev[comp] = dc;
    if (comp) {
        put_bits(b, MAX(2U, n), n < 2 ? n : (1U << n) - 2);
    } else if (n <= 5) {
        put_bits(b, n ? 3 : 2, n ? n + 1 : 0);
    } else {
        put_bits(b, n - 2, (1U << (n - 2)) - 2);
    }
    put_bits(b, n, delta < 0 ? delta - 1 : delta);
}

static void put_ac(VideoBits *b, unsigned symbol)
{
    put_bits(b, b->size[symbol], b->code[symbol]);
}

static void luma_block(VideoBits *b, const int *samples, int sum, bool flat)
{
    /* Orthonormal 8-point DCT basis scaled by 256. */
    static const int basis[8][8] = {
        { 90, 90, 90, 90, 90, 90, 90, 90 },
        { 126, 106, 71, 25, -25, -71, -106, -126 },
        { 118, 49, -49, -118, -118, -49, 49, 118 },
        { 106, -25, -126, -71, 71, 126, 25, -106 },
        { 90, -90, -90, 90, 90, -90, -90, 90 },
        { 71, -126, 25, 106, -106, -25, 126, -71 },
        { 49, -118, 118, -49, -49, 118, -118, 49 },
        { 25, -71, 106, -126, 126, -106, 71, -25 },
    };
    static const uint8_t zigzag[64] = {
        0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
        12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
        35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
        58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    };
    int rows[8][8];
    unsigned run = 0;

    put_dc(b, 0, sum / (8 * b->quant[0]));
    if (flat) {
        put_ac(b, 0);
        return;
    }
    for (int y = 0; y < 8; y++) {
        for (int u = 0; u < 8; u++) {
            int v = 0;

            for (int x = 0; x < 8; x++) {
                v += basis[u][x] * samples[y * 8 + x];
            }
            rows[y][u] = v;
        }
    }
    for (int k = 1; k < 64; k++) {
        int i = zigzag[k], v = 0;
        int divisor = 65536 * b->quant[i];
        unsigned n;

        for (int y = 0; y < 8; y++) {
            v += rows[y][i % 8] * basis[i / 8][y];
        }
        v = (v + (v < 0 ? -divisor / 2 : divisor / 2)) / divisor;
        if (!v) {
            run++;
            continue;
        }
        while (run >= 16) {
            put_ac(b, 0xf0);
            run -= 16;
        }
        n = magnitude(v);
        put_ac(b, run * 16 + n);
        put_bits(b, n, v < 0 ? v - 1 : v);
        run = 0;
    }
    if (run) {
        put_ac(b, 0);
    }
}

size_t ast2400_encode_frame(const uint8_t *pixels, uint8_t *out,
                            unsigned quality, bool yuv420)
{
    /* Approximate ASPEED quantization using the Annex K luma matrix. */
    static const uint8_t base[] = {
        16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
        14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
        18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
        49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99,
    };
    static const int scale[] = {125, 108, 90, 72, 56, 38, 19, 13, 10, 7, 4, 2};
    static const int uv[] = {31, 27, 22, 18, 13, 9, 4, 3, 2, 2, 1, 1};
    int step = yuv420 ? 16 : 8;
    VideoBits b = { .data = out };

    if (quality >= ARRAY_SIZE(scale)) {
        return 0;
    }
    init_codes(&b);
    for (int i = 0; i < 64; i++) {
        b.quant[i] = MAX(1, (base[i] * scale[quality] + 50) / 100);
    }
    for (int y = 0; y < VE_HEIGHT; y += step) {
        for (int x = 0; x < VE_WIDTH; x += step) {
            int u = 0, v = 0;
            int divisor = step * step * 256 * uv[quality];

            put_bits(&b, 4, 0);
            for (int j = 0; j < step; j += 8) {
                for (int i = 0; i < step; i += 8) {
                    int samples[64], sum = 0;
                    bool flat = true;

                    for (int yy = 0; yy < 8; yy++) {
                        const uint8_t *p = pixels +
                            ((y + j + yy) * VE_WIDTH + x + i) * 3;
                        for (int xx = 0; xx < 8; xx++, p += 3) {
                            /* Studio-range BT.601 YCbCr centered on 128. */
                            int l = (66 * p[0] + 129 * p[1] + 25 * p[2] +
                                     128) / 256 - 112;
                            samples[yy * 8 + xx] = l;
                            flat &= l == samples[0];
                            sum += l;
                            u += -38 * p[0] - 74 * p[1] + 112 * p[2];
                            v += 112 * p[0] - 94 * p[1] - 18 * p[2];
                        }
                    }
                    luma_block(&b, samples, sum, flat);
                }
            }
            put_dc(&b, 1, u * 8 / divisor);
            put_bits(&b, 2, 0);
            put_dc(&b, 2, v * 8 / divisor);
            put_bits(&b, 2, 0);
        }
    }
    put_bits(&b, 4, 9);
    put_bits(&b, 31, 0);
    if (b.len > VE_MAX_STREAM - 16) {
        return 0;
    }
    /* Leave a whole word of lookahead after the end marker. */
    memset(out + b.len, 0, 16);
    return ROUND_UP(b.len + 4, 16);
}
