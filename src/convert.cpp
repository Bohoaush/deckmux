#include "convert.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <endian.h>
#include <vector>

#include "DeckLinkAPI.h"

// Compile the hot loops for AVX2 as well and pick at load time. Their buffers
// never overlap, which 'ivdep' tells the compiler so that it can vectorise.
#if defined(__x86_64__)
#define HOT __attribute__((target_clones("avx2", "default")))
#else
#define HOT
#endif

namespace deckmux {

namespace {

// One row in an intermediate form with 10 bits per component: either 4:2:2
// video-level Y'CbCr or full-range R'G'B'.
struct Row {
    std::vector<uint16_t> a, b, c;
    void resize(long width) {
        // Room for whole packing groups, so that tails need no special case.
        size_t size = width + 64;
        if (a.size() < size) a.resize(size), b.resize(size), c.resize(size);
    }
};

inline int clamp10(int value) { return std::max(0, std::min(1023, value)); }

// Both Y'CbCr formats store the components in the order Cb Y Cr Y.

void unpackYuv(uint32_t format, const uint8_t* source, long width, Row& row) {
    if (format == bmdFormat8BitYUV) {
        for (long i = 0; i < (width + 1) / 2; i++, source += 4) {
            row.b[i] = source[0] << 2;
            row.a[2 * i] = source[1] << 2;
            row.c[i] = source[2] << 2;
            row.a[2 * i + 1] = source[3] << 2;
        }
        return;
    }
    const uint32_t* words = reinterpret_cast<const uint32_t*>(source);
    uint16_t *y = row.a.data(), *cb = row.b.data(), *cr = row.c.data();
    for (long x = 0; x < width; x += 6, words += 4, y += 6, cb += 3, cr += 3) {
        uint32_t w0 = le32toh(words[0]), w1 = le32toh(words[1]), w2 = le32toh(words[2]), w3 = le32toh(words[3]);
        cb[0] = w0 & 1023, y[0] = w0 >> 10 & 1023, cr[0] = w0 >> 20 & 1023;
        y[1] = w1 & 1023, cb[1] = w1 >> 10 & 1023, y[2] = w1 >> 20 & 1023;
        cr[1] = w2 & 1023, y[3] = w2 >> 10 & 1023, cb[2] = w2 >> 20 & 1023;
        y[4] = w3 & 1023, cr[2] = w3 >> 10 & 1023, y[5] = w3 >> 20 & 1023;
    }
}

void packYuv(uint32_t format, Row& row, long width, uint8_t* target) {
    uint16_t *y = row.a.data(), *cb = row.b.data(), *cr = row.c.data();
    if (format == bmdFormat8BitYUV) {
        for (long i = 0; i < width / 2; i++, target += 4) {
            target[0] = cb[i] >> 2;
            target[1] = y[2 * i] >> 2;
            target[2] = cr[i] >> 2;
            target[3] = y[2 * i + 1] >> 2;
        }
        return;
    }
    uint32_t* words = reinterpret_cast<uint32_t*>(target);
    for (long x = 0; x < width; x += 6, words += 4, y += 6, cb += 3, cr += 3) {
        words[0] = htole32(cb[0] | y[0] << 10 | cr[0] << 20);
        words[1] = htole32(y[1] | cb[1] << 10 | y[2] << 20);
        words[2] = htole32(cr[1] | y[3] << 10 | cb[2] << 20);
        words[3] = htole32(y[4] | cr[2] << 10 | y[5] << 20);
    }
}

// The 8-bit RGB formats are full range, the 10-bit ones use video levels.

HOT void unpackRgb(uint32_t format, const uint8_t* source, long width, Row& row) {
    uint16_t *r = row.a.data(), *g = row.b.data(), *b = row.c.data();
    const uint32_t* words = reinterpret_cast<const uint32_t*>(source);
    if (format == bmdFormat8BitBGRA || format == bmdFormat8BitARGB) {
        bool bgra = format == bmdFormat8BitBGRA;
#pragma GCC ivdep
        for (long x = 0; x < width; x++) {
            uint32_t word = bgra ? le32toh(words[x]) : be32toh(words[x]);
            uint32_t red = word >> 16 & 255, green = word >> 8 & 255, blue = word & 255;
            r[x] = red << 2 | red >> 6;
            g[x] = green << 2 | green >> 6;
            b[x] = blue << 2 | blue >> 6;
        }
        return;
    }
    int shift = format == bmdFormat10BitRGB ? 0 : 2;
    bool little = format == bmdFormat10BitRGBXLE;
    auto expand = [](uint32_t value) { return clamp10((int(value & 1023) - 64) * 1023 / 876); };
#pragma GCC ivdep
    for (long x = 0; x < width; x++) {
        uint32_t word = (little ? le32toh(words[x]) : be32toh(words[x])) >> shift;
        r[x] = expand(word >> 20);
        g[x] = expand(word >> 10);
        b[x] = expand(word);
    }
}

HOT void packRgb(uint32_t format, const Row& row, long width, uint8_t* target) {
    const uint16_t *r = row.a.data(), *g = row.b.data(), *b = row.c.data();
    uint32_t* words = reinterpret_cast<uint32_t*>(target);
    if (format == bmdFormat8BitBGRA || format == bmdFormat8BitARGB) {
        bool bgra = format == bmdFormat8BitBGRA;
#pragma GCC ivdep
        for (long x = 0; x < width; x++) {
            uint32_t word = 0xFF000000u | uint32_t(r[x] >> 2) << 16 | uint32_t(g[x] >> 2) << 8 | b[x] >> 2;
            words[x] = bgra ? htole32(word) : htobe32(word);
        }
        return;
    }
    int shift = format == bmdFormat10BitRGB ? 0 : 2;
    bool little = format == bmdFormat10BitRGBXLE;
    auto compress = [](uint32_t value) { return 64 + (value * 876 + 511) / 1023; };
#pragma GCC ivdep
    for (long x = 0; x < width; x++) {
        uint32_t word = (compress(r[x]) << 20 | compress(g[x]) << 10 | compress(b[x])) << shift;
        words[x] = little ? htole32(word) : htobe32(word);
    }
}

constexpr int kBits = 14;
constexpr int kHalf = 1 << (kBits - 1);

struct Coefficients {
    int16_t y, crR, cbG, crG, cbB;                 // Y'CbCr to R'G'B', 13 fractional bits
    int rY, gY, bY, rCb, gCb, bCb, rCr, gCr, bCr;  // and back, kBits
};

Coefficients coefficientsFor(Matrix matrix) {
    double kr = 0.2126, kb = 0.0722;
    if (matrix == Matrix::Rec601) kr = 0.299, kb = 0.114;
    if (matrix == Matrix::Rec2020) kr = 0.2627, kb = 0.0593;
    double kg = 1 - kr - kb;
    auto fixed = [](double value) { return int(lround(value * (1 << kBits))); };
    auto narrow = [](double value) { return int16_t(lround(value * (1 << 13))); };
    double luma = 1023.0 / 876, chroma = 1023.0 / 896;
    double cbScale = 1 / (2 * (1 - kb)) / chroma, crScale = 1 / (2 * (1 - kr)) / chroma;
    return {narrow(luma),
            narrow(2 * (1 - kr) * chroma),
            narrow(2 * kb * (1 - kb) / kg * chroma),
            narrow(2 * kr * (1 - kr) / kg * chroma),
            narrow(2 * (1 - kb) * chroma),
            fixed(kr / luma), fixed(kg / luma), fixed(kb / luma),
            fixed(-kr * cbScale), fixed(-kg * cbScale), fixed((1 - kb) * cbScale),
            fixed((1 - kr) * crScale), fixed(-kg * crScale), fixed(-kb * crScale)};
}

// 16-bit arithmetic processes twice as many pixels at a time. With coefficients
// of 13 fractional bits and components scaled by 32, products have 2 left over.
inline int16_t high(int16_t a, int16_t b) { return (int32_t(a) * b) >> 16; }
inline int16_t finish(int16_t value) {
    int16_t rounded = int16_t(value + 2) >> 2;
    int16_t positive = rounded < 0 ? int16_t(0) : rounded;
    return positive > 1023 ? int16_t(1023) : positive;
}

HOT void yuvToRgb(const Row& yuv, Row& rgb, Row& chroma, long width, const Coefficients& coefficients) {
    const Coefficients k = coefficients;
    const uint16_t *y = yuv.a.data(), *cbIn = yuv.b.data(), *crIn = yuv.c.data();
    uint16_t *cb = chroma.a.data(), *cr = chroma.b.data();
    uint16_t *r = rgb.a.data(), *g = rgb.b.data(), *b = rgb.c.data();
    // Bring chroma to full width; odd pixels sit between two chroma samples.
    long pairs = width / 2;
#pragma GCC ivdep
    for (long i = 0; i < pairs; i++) {
        cb[2 * i] = cbIn[i];
        cr[2 * i] = crIn[i];
        cb[2 * i + 1] = (cbIn[i] + cbIn[i + 1] + 1) >> 1;
        cr[2 * i + 1] = (crIn[i] + crIn[i + 1] + 1) >> 1;
    }
    cb[2 * pairs - 1] = cbIn[pairs - 1];
    cr[2 * pairs - 1] = crIn[pairs - 1];
#pragma GCC ivdep
    for (long x = 0; x < width; x++) {
        int16_t luma = high((y[x] - 64) * 32, k.y), u = (cb[x] - 512) * 32, v = (cr[x] - 512) * 32;
        r[x] = finish(luma + high(v, k.crR));
        g[x] = finish(luma - high(u, k.cbG) - high(v, k.crG));
        b[x] = finish(luma + high(u, k.cbB));
    }
}

HOT void rgbToYuv(const Row& rgb, Row& yuv, long width, const Coefficients& coefficients) {
    const Coefficients k = coefficients;
    const uint16_t *r = rgb.a.data(), *g = rgb.b.data(), *b = rgb.c.data();
    uint16_t *y = yuv.a.data(), *cb = yuv.b.data(), *cr = yuv.c.data();
#pragma GCC ivdep
    for (long x = 0; x < width; x++)
        y[x] = ((r[x] * k.rY + g[x] * k.gY + b[x] * k.bY + kHalf) >> kBits) + 64;
#pragma GCC ivdep
    for (long i = 0; i < width / 2; i++) {
        int red = r[2 * i] + r[2 * i + 1], green = g[2 * i] + g[2 * i + 1], blue = b[2 * i] + b[2 * i + 1];
        cb[i] = ((red * k.rCb + green * k.gCb + blue * k.bCb + 2 * kHalf) >> (kBits + 1)) + 512;
        cr[i] = ((red * k.rCr + green * k.gCr + blue * k.bCr + 2 * kHalf) >> (kBits + 1)) + 512;
    }
}

// The most common conversion by far: 10-bit capture, 8-bit application.
void v210To2vuy(const uint8_t* source, uint8_t* target, long width) {
    const uint32_t* words = reinterpret_cast<const uint32_t*>(source);
    long components = width * 2, i = 0;
    for (; i + 4 <= components; i += 3) {
        uint32_t word = le32toh(*words++);
        uint32_t bytes = htole32((word >> 2 & 0xFF) | (word >> 4 & 0xFF00) | (word >> 6 & 0xFF0000));
        memcpy(target + i, &bytes, 4);
    }
    uint32_t word = le32toh(*words);
    for (; i < components; i++, word >>= 10) target[i] = word >> 2 & 0xFF;
}

}  // namespace

long rowBytesFor(uint32_t pixelFormat, long width) {
    switch (pixelFormat) {
        case bmdFormat8BitYUV: return width * 2;
        case bmdFormat10BitYUV: return (width + 47) / 48 * 128;
        case bmdFormat8BitARGB:
        case bmdFormat8BitBGRA: return width * 4;
        case bmdFormat10BitRGB:
        case bmdFormat10BitRGBX:
        case bmdFormat10BitRGBXLE: return (width + 63) / 64 * 256;
        default: return 0;
    }
}

bool isRgb(uint32_t pixelFormat) { return pixelFormat != bmdFormat8BitYUV && pixelFormat != bmdFormat10BitYUV; }

void convertFrame(uint32_t sourceFormat, const uint8_t* source, long sourceRowBytes, uint32_t targetFormat,
                  uint8_t* target, long targetRowBytes, long width, long height, Matrix matrix) {
    if (sourceFormat == targetFormat && sourceRowBytes == targetRowBytes) {
        memcpy(target, source, size_t(sourceRowBytes) * height);
        return;
    }
    static thread_local Row input, output, chroma;
    input.resize(width), output.resize(width), chroma.resize(width);
    Coefficients coefficients = coefficientsFor(matrix);
    for (long line = 0; line < height; line++, source += sourceRowBytes, target += targetRowBytes) {
        if (sourceFormat == targetFormat) {
            memcpy(target, source, std::min(sourceRowBytes, targetRowBytes));
        } else if (sourceFormat == bmdFormat10BitYUV && targetFormat == bmdFormat8BitYUV) {
            v210To2vuy(source, target, width);
        } else if (isRgb(sourceFormat)) {
            unpackRgb(sourceFormat, source, width, input);
            if (isRgb(targetFormat)) {
                packRgb(targetFormat, input, width, target);
            } else {
                rgbToYuv(input, output, width, coefficients);
                packYuv(targetFormat, output, width, target);
            }
        } else {
            unpackYuv(sourceFormat, source, width, input);
            if (isRgb(targetFormat)) {
                yuvToRgb(input, output, chroma, width, coefficients);
                packRgb(targetFormat, output, width, target);
            } else {
                packYuv(targetFormat, input, width, target);
            }
        }
    }
}

void fillBlack(uint32_t pixelFormat, uint8_t* target, long rowBytes, long width, long height) {
    if (height <= 0) return;
    Row row;
    row.resize(width);
    if (isRgb(pixelFormat)) {
        packRgb(pixelFormat, row, width, target);
    } else {
        std::fill(row.a.begin(), row.a.end(), 64);
        std::fill(row.b.begin(), row.b.end(), 512);
        std::fill(row.c.begin(), row.c.end(), 512);
        packYuv(pixelFormat, row, width, target);
    }
    for (long line = 1; line < height; line++) memcpy(target + line * rowBytes, target, rowBytes);
}

void convertAudio(const int32_t* source, uint32_t sourceChannels, uint8_t* target, uint32_t targetBits,
                  uint32_t targetChannels, uint32_t samples) {
    int32_t* wide = reinterpret_cast<int32_t*>(target);
    int16_t* narrow = reinterpret_cast<int16_t*>(target);
    for (uint32_t i = 0; i < samples; i++, source += sourceChannels) {
        for (uint32_t channel = 0; channel < targetChannels; channel++) {
            int32_t value = channel < sourceChannels ? source[channel] : 0;
            if (targetBits == 32) *wide++ = value;
            else *narrow++ = value >> 16;
        }
    }
}

}  // namespace deckmux
