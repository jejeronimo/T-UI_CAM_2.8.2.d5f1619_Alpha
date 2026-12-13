// GalleryJpegEnc.h — minimal STREAMING baseline JPEG encoder for the T-Gallery "Convert" button
// (2026-11-20).
//
// WHY A HAND-WRITTEN ENCODER: converting a photo to a smaller size means decoding it, shrinking it
// and RE-ENCODING it, and this device has ~800KB of free PSRAM — a 1600x1200 RGB image alone is
// 3.8MB, so the usual "decode everything, resize, encode everything" is impossible. This encoder
// takes the picture one MCU row (16 pixel rows) at a time and writes the JPEG bytes out as it goes,
// so the whole pipeline (see tdeck_gallery_convert() in GalleryBridge.cpp) never holds more than a
// few dozen rows of pixels. esp_new_jpeg's encoder needs the whole raw image in RAM (apart from a
// block mode that can't be exercised without the hardware), so it isn't used here.
//
// Output: baseline, 4:2:0, the standard (Annex K) quantisation + Huffman tables, quality 1..100
// scaled the libjpeg way. Pure C++, no firmware dependencies (host-testable): bytes leave through a
// WriteFn callback. Not thread-safe; one Encoder per file.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gjenc
{

typedef bool (*WriteFn)(void *user, const uint8_t *data, size_t len);

constexpr int kOutBuf = 4096;

struct Encoder {
    WriteFn write;
    void *user;
    bool ok;
    int olen;
    uint32_t bitBuf;
    int bitCnt;
    int lastDC[3];
    int width, height;
    int mcuCols;
    float rq[2][64];        // reciprocal quantiser incl. AAN scale factors, [0]=luma [1]=chroma, natural order
    uint8_t qzz[2][64];     // quantiser values in ZIGZAG order (for the DQT segment)
    uint16_t dcCode[2][12]; // Huffman codes: [0]=luma [1]=chroma
    uint8_t dcLen[2][12];
    uint16_t acCode[2][256];
    uint8_t acLen[2][256];
    uint8_t obuf[kOutBuf];
};

// ---- standard tables (JPEG spec, Annex K) ----------------------------------------------------
static const uint8_t kQLuma[64] = {16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
                                   14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
                                   18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
                                   49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
static const uint8_t kQChroma[64] = {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
                                     24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
                                     99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
                                     99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};
static const uint8_t kZigzag[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
                                    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                                    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                                    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

static const uint8_t kDcBits[2][16] = {{0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},
                                       {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0}};
static const uint8_t kDcVals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

static const uint8_t kAcBits[2][16] = {{0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
                                       {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77}};
static const uint8_t kAcVals[2][162] = {
    {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
     0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
     0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
     0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
     0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
     0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
     0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
     0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
     0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa},
    {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
     0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
     0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36,
     0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
     0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
     0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
     0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
     0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
     0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa}};

// ---- output plumbing -------------------------------------------------------------------------
inline void flushOut(Encoder &e)
{
    if (e.olen > 0) {
        if (e.ok && !e.write(e.user, e.obuf, (size_t)e.olen))
            e.ok = false;
        e.olen = 0;
    }
}

inline void putByte(Encoder &e, uint8_t b)
{
    if (e.olen >= kOutBuf)
        flushOut(e);
    e.obuf[e.olen++] = b;
}

inline void putBytes(Encoder &e, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        putByte(e, p[i]);
}

inline void putBits(Encoder &e, uint32_t code, int len)
{
    e.bitBuf = (e.bitBuf << len) | (code & ((1u << len) - 1));
    e.bitCnt += len;
    while (e.bitCnt >= 8) {
        uint8_t b = (uint8_t)(e.bitBuf >> (e.bitCnt - 8));
        putByte(e, b);
        if (b == 0xFF)
            putByte(e, 0x00); // byte stuffing
        e.bitCnt -= 8;
    }
}

// canonical Huffman code assignment (JPEG spec C.2)
inline void buildHuff(const uint8_t *bits, const uint8_t *vals, uint16_t *code, uint8_t *len)
{
    uint32_t c = 0;
    int k = 0;
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < bits[l - 1]; i++) {
            code[vals[k]] = (uint16_t)c;
            len[vals[k]] = (uint8_t)l;
            k++;
            c++;
        }
        c <<= 1;
    }
}

// ---- headers ---------------------------------------------------------------------------------
inline void putMarker(Encoder &e, uint8_t m)
{
    putByte(e, 0xFF);
    putByte(e, m);
}
inline void put16(Encoder &e, int v)
{
    putByte(e, (uint8_t)(v >> 8));
    putByte(e, (uint8_t)v);
}

// orientSteps: clockwise quarter turns to record as an EXIF Orientation tag (0 = write none) — same
// 36-byte APP1 layout tdeck_gallery_rotate_file() inserts, so the gallery's own EXIF reader parses it.
// Returns false (and encoder.ok == false) if the very first write already failed.
inline bool begin(Encoder &e, WriteFn write, void *user, int width, int height, int quality, int orientSteps)
{
    memset(&e, 0, sizeof(e));
    e.write = write;
    e.user = user;
    e.ok = true;
    e.width = width;
    e.height = height;
    e.mcuCols = (width + 15) / 16;
    if (quality < 1)
        quality = 1;
    if (quality > 100)
        quality = 100;
    int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;

    // AAN scale factors (see fdct8() below)
    static const float aan[8] = {1.0f, 1.387039845f, 1.306562965f, 1.175875602f,
                                 1.0f, 0.785694958f, 0.541196100f, 0.275899379f};
    for (int t = 0; t < 2; t++) {
        const uint8_t *base = t == 0 ? kQLuma : kQChroma;
        int qn[64]; // scaled quantiser, natural order
        for (int i = 0; i < 64; i++) {
            int q = (base[i] * scale + 50) / 100;
            if (q < 1)
                q = 1;
            if (q > 255)
                q = 255;
            qn[i] = q;
            int r = i >> 3, c = i & 7;
            e.rq[t][i] = 1.0f / ((float)q * aan[r] * aan[c] * 8.0f);
        }
        for (int z = 0; z < 64; z++) // DQT wants zigzag order
            e.qzz[t][z] = (uint8_t)qn[kZigzag[z]];
        buildHuff(kDcBits[t], kDcVals, e.dcCode[t], e.dcLen[t]);
        buildHuff(kAcBits[t], kAcVals[t], e.acCode[t], e.acLen[t]);
    }

    putMarker(e, 0xD8); // SOI
    // JFIF APP0
    static const uint8_t jfif[] = {'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0};
    putMarker(e, 0xE0);
    put16(e, 2 + (int)sizeof(jfif));
    putBytes(e, jfif, sizeof(jfif));
    if (orientSteps > 0 && orientSteps < 4) {
        static const uint16_t kOrientVal[4] = {1, 6, 3, 8};
        uint16_t val = kOrientVal[orientSteps];
        const uint8_t app1[36] = {0xFF, 0xE1, 0x00, 0x22, 'E',  'x',  'i',  'f',  0x00, 0x00, 'I',  'I',
                                  0x2A, 0x00, 0x08, 0x00, 0x00, 0x00, 0x01, 0x00, 0x12, 0x01, 0x03, 0x00,
                                  0x01, 0x00, 0x00, 0x00, (uint8_t)(val & 0xFF), (uint8_t)(val >> 8), 0x00, 0x00,
                                  0x00, 0x00, 0x00, 0x00};
        putBytes(e, app1, sizeof(app1));
    }
    // DQT x2
    for (int t = 0; t < 2; t++) {
        putMarker(e, 0xDB);
        put16(e, 67);
        putByte(e, (uint8_t)t);
        putBytes(e, e.qzz[t], 64);
    }
    // SOF0: 8-bit, 3 components, Y 2x2 / Cb 1x1 / Cr 1x1
    putMarker(e, 0xC0);
    put16(e, 17);
    putByte(e, 8);
    put16(e, height);
    put16(e, width);
    putByte(e, 3);
    putByte(e, 1); putByte(e, 0x22); putByte(e, 0);
    putByte(e, 2); putByte(e, 0x11); putByte(e, 1);
    putByte(e, 3); putByte(e, 0x11); putByte(e, 1);
    // DHT x4 (class<<4 | id)
    for (int cls = 0; cls < 2; cls++) {
        for (int t = 0; t < 2; t++) {
            const uint8_t *bits = cls == 0 ? kDcBits[t] : kAcBits[t];
            const uint8_t *vals = cls == 0 ? kDcVals : kAcVals[t];
            int n = 0;
            for (int i = 0; i < 16; i++)
                n += bits[i];
            putMarker(e, 0xC4);
            put16(e, 2 + 1 + 16 + n);
            putByte(e, (uint8_t)((cls << 4) | t));
            putBytes(e, bits, 16);
            putBytes(e, vals, (size_t)n);
        }
    }
    // SOS
    putMarker(e, 0xDA);
    put16(e, 12);
    putByte(e, 3);
    putByte(e, 1); putByte(e, 0x00);
    putByte(e, 2); putByte(e, 0x11);
    putByte(e, 3); putByte(e, 0x11);
    putByte(e, 0); putByte(e, 63); putByte(e, 0);
    return e.ok;
}

// ---- DCT + quantise + entropy-code one 8x8 block ----------------------------------------------
// In-place 1-D AAN forward DCT on 8 values spaced `s` apart (output still carries the AAN scale
// factors, which begin() folded into rq[]).
inline void fdct8(float *d, int s)
{
    float d0 = d[0], d1 = d[s], d2 = d[2 * s], d3 = d[3 * s], d4 = d[4 * s], d5 = d[5 * s], d6 = d[6 * s],
          d7 = d[7 * s];
    float tmp0 = d0 + d7, tmp7 = d0 - d7;
    float tmp1 = d1 + d6, tmp6 = d1 - d6;
    float tmp2 = d2 + d5, tmp5 = d2 - d5;
    float tmp3 = d3 + d4, tmp4 = d3 - d4;
    float tmp10 = tmp0 + tmp3, tmp13 = tmp0 - tmp3;
    float tmp11 = tmp1 + tmp2, tmp12 = tmp1 - tmp2;
    d0 = tmp10 + tmp11;
    d4 = tmp10 - tmp11;
    float z1 = (tmp12 + tmp13) * 0.707106781f;
    d2 = tmp13 + z1;
    d6 = tmp13 - z1;
    tmp10 = tmp4 + tmp5;
    tmp11 = tmp5 + tmp6;
    tmp12 = tmp6 + tmp7;
    float z5 = (tmp10 - tmp12) * 0.382683433f;
    float z2 = tmp10 * 0.541196100f + z5;
    float z4 = tmp12 * 1.306562965f + z5;
    float z3 = tmp11 * 0.707106781f;
    float z11 = tmp7 + z3, z13 = tmp7 - z3;
    d[5 * s] = z13 + z2;
    d[3 * s] = z13 - z2;
    d[s] = z11 + z4;
    d[7 * s] = z11 - z4;
    d[0] = d0;
    d[2 * s] = d2;
    d[4 * s] = d4;
    d[6 * s] = d6;
}

inline int bitLen(int v) // v >= 0
{
    int n = 0;
    while (v) {
        n++;
        v >>= 1;
    }
    return n;
}

// blk: 64 level-shifted samples (natural order), clobbered. comp: 0 = Y, 1 = Cb, 2 = Cr.
inline void encodeBlock(Encoder &e, float *blk, int comp)
{
    const int t = comp == 0 ? 0 : 1;
    for (int r = 0; r < 8; r++)
        fdct8(blk + r * 8, 1);
    for (int c = 0; c < 8; c++)
        fdct8(blk + c, 8);

    int q[64];
    for (int z = 0; z < 64; z++) {
        int nat = kZigzag[z];
        float v = blk[nat] * e.rq[t][nat];
        q[z] = (int)(v < 0 ? v - 0.5f : v + 0.5f);
    }

    // DC
    int diff = q[0] - e.lastDC[comp];
    e.lastDC[comp] = q[0];
    int a = diff < 0 ? -diff : diff;
    int nb = bitLen(a);
    putBits(e, e.dcCode[t][nb], e.dcLen[t][nb]);
    if (nb)
        putBits(e, (uint32_t)(diff < 0 ? diff - 1 : diff), nb);

    // AC
    int run = 0;
    for (int z = 1; z < 64; z++) {
        int v = q[z];
        if (v == 0) {
            run++;
            continue;
        }
        while (run > 15) {
            putBits(e, e.acCode[t][0xF0], e.acLen[t][0xF0]);
            run -= 16;
        }
        int av = v < 0 ? -v : v;
        int s = bitLen(av);
        int sym = (run << 4) | s;
        putBits(e, e.acCode[t][sym], e.acLen[t][sym]);
        putBits(e, (uint32_t)(v < 0 ? v - 1 : v), s);
        run = 0;
    }
    if (run > 0)
        putBits(e, e.acCode[t][0x00], e.acLen[t][0x00]);
}

// Encodes one MCU row = 16 pixel rows. rgb = 16 rows of `width` RGB888 pixels, `strideBytes` apart.
// Rows/columns past the image edge are never read beyond what the caller supplied: columns >= width
// repeat the last column (the caller must have padded missing ROWS itself — see tdeck_gallery_convert()).
inline bool encodeMcuRow(Encoder &e, const uint8_t *rgb, int strideBytes)
{
    float yb[4][64], cb[64], cr[64];
    for (int mx = 0; mx < e.mcuCols; mx++) {
        float cbSum[8][8], crSum[8][8];
        memset(cbSum, 0, sizeof(cbSum));
        memset(crSum, 0, sizeof(crSum));
        for (int py = 0; py < 16; py++) {
            const uint8_t *row = rgb + (size_t)py * strideBytes;
            for (int px = 0; px < 16; px++) {
                int x = mx * 16 + px;
                if (x >= e.width)
                    x = e.width - 1;
                const uint8_t *p = row + (size_t)x * 3;
                float r = p[0], g = p[1], b = p[2];
                float y = 0.299f * r + 0.587f * g + 0.114f * b - 128.0f;
                float u = -0.168736f * r - 0.331264f * g + 0.5f * b;
                float v = 0.5f * r - 0.418688f * g - 0.081312f * b;
                int blk = (py >> 3) * 2 + (px >> 3);
                yb[blk][(py & 7) * 8 + (px & 7)] = y;
                cbSum[py >> 1][px >> 1] += u;
                crSum[py >> 1][px >> 1] += v;
            }
        }
        for (int i = 0; i < 8; i++)
            for (int j = 0; j < 8; j++) {
                cb[i * 8 + j] = cbSum[i][j] * 0.25f;
                cr[i * 8 + j] = crSum[i][j] * 0.25f;
            }
        for (int b = 0; b < 4; b++)
            encodeBlock(e, yb[b], 0);
        encodeBlock(e, cb, 1);
        encodeBlock(e, cr, 2);
        if (!e.ok)
            return false;
    }
    return e.ok;
}

inline bool finish(Encoder &e)
{
    if (e.bitCnt > 0)
        putBits(e, 0xFF, 8 - e.bitCnt); // pad the last partial byte with 1-bits (this flushes it)
    putMarker(e, 0xD9);
    flushOut(e);
    return e.ok;
}

} // namespace gjenc
