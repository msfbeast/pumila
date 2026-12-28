#pragma once
// Metal Performance Shaders' integral image on the CPU, for a machine without a V3D: sum_rgba_columns and sum_rgba_rows
// of MPSImage. WindowServer averages the desktop picture with them, and MPS aborts it if they cannot be made.
// Formats are numeric MTLPixelFormats.
#include "../integral.h"

typedef struct {
    uint8_t *base;
    size_t length, pitch, format, width, height;
} MalumSumImage;

static inline size_t malum_sum_unit(size_t format) {
    return format == 70 || format == 80 ? 4 : format == 115 ? 8 : format == 125 ? 16 : 0;
}

static inline int malum_sum_fits(const MalumSumImage *t) {
    const size_t unit = malum_sum_unit(t->format);
    return unit && t->base && t->width && t->height && t->pitch / unit >= t->width &&
           t->length >= t->width * unit && t->height - 1 <= (t->length - t->width * unit) / t->pitch;
}

static inline void malum_sum_read(const MalumSumImage *t, size_t x, size_t y, float out[4]) {
    const uint8_t *p = t->base + y * t->pitch + x * malum_sum_unit(t->format);
    if (t->format == 125) {
        __builtin_memcpy(out, p, 16);
    } else if (t->format == 115) {
        _Float16 h[4];
        __builtin_memcpy(h, p, 8);
        for (int k = 0; k < 4; ++k) out[k] = (float)h[k];
    } else {
        const int swap = t->format == 80;
        for (int k = 0; k < 4; ++k) out[k] = (float)p[swap && k < 3 ? 2 - k : k] * (1.f / 255);
    }
}

// arguments (buffer 0): the source's origin, the destination's origin and the size, two 16-bit numbers each.
// zero: what lies outside the source is 0, otherwise its nearest pixel. lines: threads started, one a line.
// 0: nothing was written.
static inline int malum_sum_run(const char *name, const MalumSumImage *src, const MalumSumImage *dst,
                                const uint8_t *arguments, size_t length, size_t lines, int zero) {
    static const char kColumns[] = "sum_rgba_columns", kRows[] = "sum_rgba_rows";
    const int columns = name && !strcmp(name, kColumns);
    if (!name || (!columns && strcmp(name, kRows)) || !arguments || length < 12 || !malum_sum_fits(src) ||
        !malum_sum_fits(dst) || malum_sum_unit(dst->format) < 8)
        return 0;
    uint16_t a[6];
    __builtin_memcpy(a, arguments, sizeof a);
    const size_t count = columns ? a[4] : a[5], steps = columns ? a[5] : a[4];
    for (size_t line = 0; line < count && line < lines; ++line) {
        float sum[4] = {0, 0, 0, 0};
        for (size_t step = 0; step < steps; ++step) {
            size_t x = a[0] + (columns ? line : step), y = a[1] + (columns ? step : line);
            const size_t dx = (uint16_t)(a[2] + (columns ? line : step));
            const size_t dy = (uint16_t)(a[3] + (columns ? step : line));
            const int outside = x >= src->width || y >= src->height;
            if (!outside || !zero) {
                float c[4];
                if (x >= src->width) x = src->width - 1;
                if (y >= src->height) y = src->height - 1;
                malum_sum_read(src, x, y, c);
                for (int k = 0; k < 4; ++k) sum[k] += c[k];
            }
            if (dx >= dst->width || dy >= dst->height) continue;
            uint8_t *p = dst->base + dy * dst->pitch + dx * malum_sum_unit(dst->format);
            if (dst->format == 125) {
                __builtin_memcpy(p, sum, 16);
            } else {
                const _Float16 h[4] = {(_Float16)sum[0], (_Float16)sum[1], (_Float16)sum[2], (_Float16)sum[3]};
                __builtin_memcpy(p, h, 8);
            }
        }
    }
    return 1;
}
