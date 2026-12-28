// malum-metal/cpu/sums.h against a plain reading of MPSImage's sum_rgba_columns and sum_rgba_rows, and its refusals.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cpu/sums.h"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void random_image(MalumSumImage *i, size_t format) {
    const size_t unit = malum_sum_unit(format);
    *i = (MalumSumImage){.format = format, .width = 1 + (size_t)rand() % 30, .height = 1 + (size_t)rand() % 30};
    i->pitch = i->width * unit + (size_t)(rand() % 3) * 16;
    i->length = i->pitch * (i->height - 1) + i->width * unit;
    i->base = malloc(i->length); // exact: the sanitizer sees any byte outside
    for (size_t k = 0; k < i->length; ++k) i->base[k] = (uint8_t)rand();
    for (size_t y = 0; y < i->height && unit > 4; ++y)
        for (size_t x = 0; x < i->width * 4; ++x) {
            const float f = (float)rand() / (float)RAND_MAX * 1.5f;
            const _Float16 h = (_Float16)f;
            memcpy(i->base + y * i->pitch + x * unit / 4, unit == 8 ? (const void *)&h : &f, unit / 4);
        }
}
static double component(const MalumSumImage *t, long x, long y, int k, int zero) {
    if (x >= (long)t->width || y >= (long)t->height) {
        if (zero) return 0;
        x = x < (long)t->width ? x : (long)t->width - 1;
        y = y < (long)t->height ? y : (long)t->height - 1;
    }
    const uint8_t *p = t->base + (size_t)y * t->pitch + (size_t)x * malum_sum_unit(t->format);
    _Float16 h; float f;
    switch (t->format) {
    case 70: return p[k] / 255.0;
    case 80: return p[k == 3 ? 3 : 2 - k] / 255.0;
    case 115: memcpy(&h, p + 2 * k, 2); return (double)h;
    default: memcpy(&f, p + 4 * k, 4); return f;
    }
}

int main(void) {
    static const size_t from[] = {70, 80, 115, 125}, to[] = {115, 125};
    unsigned long pixels = 0;
    for (int round = 0; round < 3000; ++round) {
        MalumSumImage s, d;
        random_image(&s, from[rand() % 4]);
        random_image(&d, to[rand() % 2]);
        const int columns = rand() & 1, zero = rand() & 1;
        const uint16_t a[6] = {(uint16_t)(rand() % 6), (uint16_t)(rand() % 6), (uint16_t)(rand() % 6),
                               (uint16_t)(rand() % 6), (uint16_t)(rand() % 34), (uint16_t)(rand() % 34)};
        const size_t lines = rand() & 3 ? 64 : (size_t)rand() % 34;
        uint8_t *before = malloc(d.length);
        memcpy(before, d.base, d.length);
        CHECK(malum_sum_run(columns ? "sum_rgba_columns" : "sum_rgba_rows", &s, &d, (const uint8_t *)a, 12, lines, zero));
        const size_t unit = malum_sum_unit(d.format);
        for (size_t y = 0; y < d.height; ++y)
            for (size_t x = 0; x < d.width; ++x) {
                const uint8_t *p = d.base + y * d.pitch + x * unit;
                const long rx = (long)x - a[2], ry = (long)y - a[3];
                if (rx < 0 || ry < 0 || rx >= a[4] || ry >= a[5] || (size_t)(columns ? rx : ry) >= lines) {
                    CHECK(!memcmp(p, before + (p - d.base), unit));
                    continue;
                }
                for (int k = 0; k < 4; ++k) {
                    double sum = 0;
                    for (long i = 0; i <= (columns ? ry : rx); ++i)
                        sum += component(&s, a[0] + (columns ? rx : i), a[1] + (columns ? i : ry), k, zero);
                    _Float16 h; float f;
                    if (unit == 8) { memcpy(&h, p + 2 * k, 2); f = (float)h; } else memcpy(&f, p + 4 * k, 4);
                    CHECK(fabs(f - sum) <= (unit == 8 ? 6e-4 : 1e-6) * (sum + 1));
                }
                ++pixels;
            }
        if (d.pitch > d.width * unit && d.height > 1)
            CHECK(!memcmp(d.base + d.width * unit, before + d.width * unit, d.pitch - d.width * unit));
        // refusals: nothing is written
        memcpy(before, d.base, d.length);
        MalumSumImage bad = s;
        bad.format = 71;
        CHECK(!malum_sum_run("sum_rgba_rows", &bad, &d, (const uint8_t *)a, 12, lines, zero));
        bad = s; bad.length -= 1;
        CHECK(!malum_sum_run("sum_rgba_rows", &bad, &d, (const uint8_t *)a, 12, lines, zero));
        CHECK(!malum_sum_run("sum_rgb_rows", &s, &d, (const uint8_t *)a, 12, lines, zero));
        CHECK(!malum_sum_run("sum_rgba_rows", &s, &d, (const uint8_t *)a, 11, lines, zero));
        CHECK(!malum_sum_run(NULL, &s, &d, (const uint8_t *)a, 12, lines, zero));
        CHECK(!memcmp(before, d.base, d.length));
        free(before); free(s.base); free(d.base);
    }
    printf("%lu pixels\n", pixels);
    return pixels > 100000 ? 0 : 1;
}
