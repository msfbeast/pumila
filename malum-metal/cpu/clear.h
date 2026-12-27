#pragma once
// Clears (part of) a texture on the CPU, from its top left corner. Formats are numeric MTLPixelFormats.
#include "../pixels.h"

typedef struct {
    uint8_t *base, *alpha; // alpha: the second plane of a two-plane surface
    size_t length, pitch, alpha_length, alpha_pitch, format, width, height;
} MalumClearTarget;

static inline int malum_clear_fits(const void *base, size_t length, size_t pitch, size_t row, size_t height) {
    return base && row && height && pitch >= row && length >= row && height - 1 <= (length - row) / pitch;
}

// One pixel of this colour. 0: a format whose layout is not known here.
static inline int malum_clear_pixel(size_t format, const float rgba[4], uint8_t out[8]) {
    uint8_t c[4];
    int zero = 1;
    for (int k = 0; k < 4; ++k) {
        const float v = rgba[k];
        zero &= v == 0;
        c[k] = !(v > 0) ? 0 : v >= 1 ? 255 : (uint8_t)(v * 255 + .5f);
    }
    memset(out, 0, 8);
    switch (format) {
    case 1:
        out[0] = c[3];
        return 1;
    case 10:
    case 11:
        out[0] = c[0];
        return 1;
    case 30:
    case 31:
        out[0] = c[0];
        out[1] = c[1];
        return 1;
    case 115: {
        const _Float16 h[4] = {(_Float16)rgba[0], (_Float16)rgba[1], (_Float16)rgba[2], (_Float16)rgba[3]};
        memcpy(out, h, sizeof h);
        return 1;
    }
    case 70:
    case 71:
    case 80:
    case 81:
    case 90:
    case 94:
    case 110:
    case 550: // extended range: zero is not stored as zero bits
    case 551:
    case 552:
    case 553:
    case 554:
    case 555:
        malum_write(out, 0, format, malum_bgra(c[2], c[1], c[0], c[3]));
        return 1;
    default:
        return zero && malum_block_side(format) == 1 && malum_bpp(format) <= 8 && format < 240;
    }
}

// 0: nothing was written.
static inline int malum_clear_run(const MalumClearTarget *t, size_t width, size_t height, const float rgba[4]) {
    const size_t unit = malum_bpp(t->format);
    uint8_t pixel[8];
    if (unit > 8 || !malum_clear_fits(t->base, t->length, t->pitch, t->width * unit, t->height) ||
        (t->alpha && !malum_clear_fits(t->alpha, t->alpha_length, t->alpha_pitch, t->width, t->height)) ||
        !malum_clear_pixel(t->format, rgba, pixel))
        return 0;
    if (width > t->width) width = t->width;
    if (height > t->height) height = t->height;
    const float a = rgba[3];
    const int cover = !(a > 0) ? 0 : a >= 1 ? 255 : (int)(a * 255 + .5f);
    for (size_t y = 0; y < height; ++y) {
        uint8_t *row = t->base + y * t->pitch;
        for (size_t x = 0; x < width; ++x) memcpy(row + x * unit, pixel, unit);
        if (t->alpha) memset(t->alpha + y * t->alpha_pitch, cover, width);
    }
    return 1;
}
