/* SPDX-License-Identifier: MIT OR X11
 *
 * Copyright © 2026 Antoni Sawicki
 *
 * Xsdl MCP - PNG encoder.
 *
 * It has its own deflate (LZ77 with fixed Huffman codes), so Xsdl needs no
 * zlib. Screens have large areas of one colour, which this compresses well.
 */
#include <stdlib.h>
#include <string.h>

#include "mcpjson.h"

#define HASH_BITS 15
#define HASH_SIZE (1 << HASH_BITS)
#define WINDOW    32768
#define MAX_MATCH 258
#define MIN_MATCH 3

typedef struct {
    uint8_t *p;                 /* next output byte */
    uint32_t bits;
    int nbits;
} BitWriter;

static const uint16_t lenBase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
    67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t lenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4,
    5, 5, 5, 5, 0
};
static const uint16_t distBase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513,
    769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
static const uint8_t distExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10,
    11, 11, 12, 12, 13, 13
};

static bool tablesReady;
static uint16_t litCode[288];   /* bit-reversed fixed Huffman code */
static uint8_t litBits[288];
static uint8_t distCode[30];    /* bit-reversed 5 bit code */
static uint8_t lenSymbol[MAX_MATCH + 1];        /* index into lenBase */
static uint32_t crcTable[256];

static unsigned
reverseBits(unsigned v, int n)
{
    unsigned r = 0;

    while (n--) {
        r = (r << 1) | (v & 1);
        v >>= 1;
    }
    return r;
}

static void
initTables(void)
{
    int i, j;

    for (i = 0; i < 288; i++) {
        unsigned code;
        int bits;

        if (i < 144) {
            code = 0x30 + (unsigned) i;
            bits = 8;
        }
        else if (i < 256) {
            code = 0x190 + (unsigned) (i - 144);
            bits = 9;
        }
        else if (i < 280) {
            code = (unsigned) (i - 256);
            bits = 7;
        }
        else {
            code = 0xc0 + (unsigned) (i - 280);
            bits = 8;
        }
        litCode[i] = (uint16_t) reverseBits(code, bits);
        litBits[i] = (uint8_t) bits;
    }
    for (i = 0; i < 30; i++)
        distCode[i] = (uint8_t) reverseBits((unsigned) i, 5);

    j = 0;
    for (i = MIN_MATCH; i <= MAX_MATCH; i++) {
        while (j < 28 && i >= lenBase[j + 1])
            j++;
        lenSymbol[i] = (uint8_t) j;
    }

    for (i = 0; i < 256; i++) {
        uint32_t c = (uint32_t) i;

        for (j = 0; j < 8; j++)
            c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
        crcTable[i] = c;
    }
    tablesReady = true;
}

static uint32_t
crc32Update(uint32_t crc, const uint8_t *data, size_t n)
{
    while (n--)
        crc = crcTable[(crc ^ *data++) & 0xff] ^ (crc >> 8);
    return crc;
}

static uint32_t
adler32(const uint8_t *data, size_t n)
{
    uint32_t a = 1, b = 0;

    while (n > 0) {
        size_t chunk = n > 5552 ? 5552 : n;

        n -= chunk;
        while (chunk--) {
            a += *data++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return (b << 16) | a;
}

static inline void
putBits(BitWriter *w, uint32_t value, int n)
{
    w->bits |= value << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        *w->p++ = (uint8_t) w->bits;
        w->bits >>= 8;
        w->nbits -= 8;
    }
}

static inline uint32_t
hash3(const uint8_t *p)
{
    uint32_t v = (uint32_t) p[0] | ((uint32_t) p[1] << 8) |
        ((uint32_t) p[2] << 16);

    return (v * 0x9e3779b1u) >> (32 - HASH_BITS);
}

/**
 * Compress `n` bytes into a zlib stream at `out`.
 * `out` must have room for n + n / 8 + 64 bytes.
 * Returns the number of bytes written, or 0 if out of memory.
 */
static size_t
zlibCompress(const uint8_t *in, size_t n, uint8_t *out)
{
    BitWriter w = { out, 0, 0 };
    int32_t *head;
    size_t i = 0;
    uint32_t adler;

    head = malloc(HASH_SIZE * sizeof(int32_t));
    if (!head)
        return 0;
    memset(head, 0xff, HASH_SIZE * sizeof(int32_t));    /* all -1 */

    *w.p++ = 0x78;              /* deflate, 32K window */
    *w.p++ = 0x01;
    putBits(&w, 1, 1);          /* last block */
    putBits(&w, 1, 2);          /* fixed Huffman codes */

    while (i < n) {
        size_t best = 0, dist = 0;

        if (i + MIN_MATCH <= n) {
            uint32_t h = hash3(in + i);
            int32_t cand = head[h];

            head[h] = (int32_t) i;
            if (cand >= 0 && i - (size_t) cand <= WINDOW) {
                size_t max = n - i < MAX_MATCH ? n - i : MAX_MATCH;
                const uint8_t *a = in + cand, *b = in + i;
                size_t len = 0;

                while (len < max && a[len] == b[len])
                    len++;
                if (len >= MIN_MATCH) {
                    best = len;
                    dist = i - (size_t) cand;
                }
            }
        }

        if (best) {
            int ls = lenSymbol[best];
            int ds = 29;
            size_t k;

            while (distBase[ds] > dist)
                ds--;
            putBits(&w, litCode[257 + ls], litBits[257 + ls]);
            if (lenExtra[ls])
                putBits(&w, (uint32_t) (best - lenBase[ls]), lenExtra[ls]);
            putBits(&w, distCode[ds], 5);
            if (distExtra[ds])
                putBits(&w, (uint32_t) (dist - distBase[ds]), distExtra[ds]);

            for (k = 1; k < best && i + k + MIN_MATCH <= n; k++)
                head[hash3(in + i + k)] = (int32_t) (i + k);
            i += best;
        }
        else {
            putBits(&w, litCode[in[i]], litBits[in[i]]);
            i++;
        }
    }

    putBits(&w, litCode[256], litBits[256]);    /* end of block */
    if (w.nbits > 0)
        putBits(&w, 0, 8 - w.nbits);
    free(head);

    adler = adler32(in, n);
    *w.p++ = (uint8_t) (adler >> 24);
    *w.p++ = (uint8_t) (adler >> 16);
    *w.p++ = (uint8_t) (adler >> 8);
    *w.p++ = (uint8_t) adler;

    return (size_t) (w.p - out);
}

static void
putBe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t) (v >> 24);
    p[1] = (uint8_t) (v >> 16);
    p[2] = (uint8_t) (v >> 8);
    p[3] = (uint8_t) v;
}

/** Write one PNG chunk. */
static void
putChunk(JBuf *out, const char *type, const uint8_t *data, size_t n)
{
    uint8_t head[8], tail[4];
    uint32_t crc;

    putBe32(head, (uint32_t) n);
    memcpy(head + 4, type, 4);
    crc = crc32Update(0xffffffffu, head + 4, 4);
    crc = crc32Update(crc, data, n);
    putBe32(tail, crc ^ 0xffffffffu);
    jbPut(out, head, 8);
    jbPut(out, data, n);
    jbPut(out, tail, 4);
}

static inline unsigned
absByte(uint8_t v)
{
    return v < 128 ? v : 256u - v;
}

/**
 * Copy the image to PNG scan lines: one filter byte, then the pixel bytes.
 * RGB lines use the filter (none, sub or up) with the smallest sum.
 */
static void
filterRows(uint8_t *dst, const uint8_t *pixels, int width, int height,
           int stride, int channels)
{
    size_t rowBytes = (size_t) width * channels;
    int y;

    for (y = 0; y < height; y++) {
        const uint8_t *row = pixels + (size_t) y * stride;
        const uint8_t *up = y > 0 ? row - stride : NULL;
        uint8_t *d = dst + (size_t) y * (rowBytes + 1);
        unsigned long sumNone = 0, sumSub = 0, sumUp = 0;
        int filter = 0;
        size_t x;

        if (channels == 3) {
            for (x = 0; x < rowBytes; x++) {
                uint8_t v = row[x];
                uint8_t left = x >= 3 ? row[x - 3] : 0;

                sumNone += absByte(v);
                sumSub += absByte((uint8_t) (v - left));
                if (up)
                    sumUp += absByte((uint8_t) (v - up[x]));
            }
            if (sumSub < sumNone)
                filter = 1;
            if (up && sumUp < (filter ? sumSub : sumNone))
                filter = 2;
        }

        *d++ = (uint8_t) filter;
        if (filter == 0) {
            memcpy(d, row, rowBytes);
        }
        else if (filter == 1) {
            for (x = 0; x < rowBytes; x++)
                d[x] = (uint8_t) (row[x] - (x >= 3 ? row[x - 3] : 0));
        }
        else {
            for (x = 0; x < rowBytes; x++)
                d[x] = (uint8_t) (row[x] - up[x]);
        }
    }
}

bool
mcpPngEncode(JBuf *out, const uint8_t *pixels, int width, int height,
             int stride, int channels, const uint8_t *palette)
{
    static const uint8_t signature[8] =
        { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    uint8_t ihdr[13];
    uint8_t *raw, *zdata;
    size_t rawLen, zlen;

    if (width <= 0 || height <= 0 || (channels != 1 && channels != 3) ||
        (channels == 1 && !palette))
        return false;
    if (!tablesReady)
        initTables();

    rawLen = ((size_t) width * channels + 1) * (size_t) height;
    raw = malloc(rawLen);
    zdata = malloc(rawLen + rawLen / 8 + 64);
    if (!raw || !zdata) {
        free(raw);
        free(zdata);
        return false;
    }

    filterRows(raw, pixels, width, height, stride, channels);
    zlen = zlibCompress(raw, rawLen, zdata);
    free(raw);
    if (!zlen) {
        free(zdata);
        return false;
    }

    jbPut(out, signature, 8);
    putBe32(ihdr, (uint32_t) width);
    putBe32(ihdr + 4, (uint32_t) height);
    ihdr[8] = 8;                                /* bits for each sample */
    ihdr[9] = channels == 1 ? 3 : 2;            /* palette or RGB */
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    putChunk(out, "IHDR", ihdr, 13);
    if (channels == 1)
        putChunk(out, "PLTE", palette, 256 * 3);
    putChunk(out, "IDAT", zdata, zlen);
    putChunk(out, "IEND", NULL, 0);
    free(zdata);

    return !out->failed;
}
