#pragma once
// The kernels behind QuartzCore's glass and material blurs on the CPU, for a machine without a V3D, from their AIR in
// macOS 27.2.1: backdrop_capture_compute_tile (one plain picture, "Kbds_TimgXhu_Isrc") takes the pixels behind a layer;
// variable_blur_copy_base_mip_compute and variable_blur_downsample_compute make ever smaller, blurrier copies of them,
// one per level of a texture.
#include "blur.h"

static inline int malum_pyramid_int16(const uint8_t *p) {
    int16_t v;
    __builtin_memcpy(&v, p, sizeof v);
    return v;
}

static inline int malum_pyramid_int32(const uint8_t *p) {
    int32_t v;
    __builtin_memcpy(&v, p, sizeof v);
    return v;
}

// Reads the texel at (x, y); outside the image, the closest one.
static inline MalumRGBA malum_pyramid_near(const MalumBlurImage *s, int x, int y) {
    x = x < 0 ? 0 : x >= s->width ? s->width - 1 : x;
    y = y < 0 ? 0 : y >= s->height ? s->height - 1 : y;
    return malum_blur_texel(s, x, y);
}

// x and y in texels, bilinear.
static inline MalumRGBA malum_pyramid_sample(const MalumBlurImage *s, float x, float y) {
    x = x < 0 ? 0 : x > (float)s->width ? (float)s->width : x;
    y = y < 0 ? 0 : y > (float)s->height ? (float)s->height : y;
    x -= .5f;
    y -= .5f;
    const int x0 = malum_blur_floor(x), y0 = malum_blur_floor(y);
    const float fx = x - (float)x0, fy = y - (float)y0;
    MalumRGBA top = malum_pyramid_near(s, x0, y0), low = top;
    if (fx > 0) top += (malum_pyramid_near(s, x0 + 1, y0) - top) * fx;
    if (!(fy > 0)) return top;
    low = malum_pyramid_near(s, x0, y0 + 1);
    if (fx > 0) low += (malum_pyramid_near(s, x0 + 1, y0 + 1) - low) * fx;
    return top + (low - top) * fy;
}

typedef struct {
    int offset[2], keep; // keep: pixels outside the picture stay as they are, otherwise they become clear
    float origin[2], step[2], limit[4];
    int bounds[4];
} MalumCapture;

// 0: not a capture this file knows (several pictures, or a border that is cleared).
static inline int malum_capture_parse(MalumCapture *c, const uint8_t *u, size_t length) {
    if (!u || length < 84 || malum_pyramid_int32(u + 8) != 1 || malum_pyramid_int32(u + 80)) return 0;
    for (int k = 0; k < 2; ++k)
        c->offset[k] = malum_pyramid_int32(u + 4 * k);
    c->keep = !malum_pyramid_int32(u + 12);
    memcpy(c->origin, u + 16, 16);
    memcpy(c->limit, u + 32, 16);
    memcpy(c->bounds, u + 48, 16);
    return malum_blur_finite(c->origin, 2) && malum_blur_finite(c->step, 2) && malum_blur_finite(c->limit, 4) &&
           c->offset[0] >= 0 && c->offset[1] >= 0;
}

// 'width' x 'height' pixels from the offset, as many as the kernel's groups of threads cover.
static inline int malum_capture_run(const MalumCapture *c, const MalumBlurImage *s, const MalumBlurImage *to,
                                    uint8_t *out, size_t width, size_t height) {
    if (!malum_blur_fits(s) || !malum_blur_fits(to)) return 0;
    const int left = to->width - c->offset[0], low = to->height - c->offset[1];
    const int w = left > 0 && (size_t)left > width ? (int)width : left;
    const int h = low > 0 && (size_t)low > height ? (int)height : low;
    const size_t bytes = to->half ? 8 : 4;
    for (int j = 0; j < h; ++j) {
        const int y = c->offset[1] + j;
        uint8_t *p = out + (size_t)y * to->pitch + (size_t)c->offset[0] * bytes;
        float v = c->origin[1] + c->step[1] * (float)y;
        v = v > c->limit[1] ? v : c->limit[1];
        v = v < c->limit[3] ? v : c->limit[3];
        for (int i = 0; i < w; ++i, p += bytes) {
            const int x = c->offset[0] + i;
            if (x < c->bounds[0] || x >= c->bounds[2] || y < c->bounds[1] || y >= c->bounds[3]) {
                if (!c->keep) memset(p, 0, bytes);
                continue;
            }
            float a = c->origin[0] + c->step[0] * (float)x;
            a = a > c->limit[0] ? a : c->limit[0];
            a = a < c->limit[2] ? a : c->limit[2];
            malum_blur_store(p, to->half, malum_pyramid_sample(s, a, v), 0);
        }
    }
    return 1;
}

typedef struct {
    int base;               // 1: the first kernel, 0: the second
    int origin[2], rect[4]; // of the picture in the first kernel's source; the rectangle's ends are included
    int border;             // 0: clear, 2: the picture again, mirrored; otherwise its last pixels
    int copy;               // the first kernel also writes level - 1, as large as 'size', without a blur
    int size[2], from, level;
    float step[2]; // of the source, from 0 to 1, for one pixel of the second kernel's output
} MalumPyramid;

static inline int malum_pyramid_parse(MalumPyramid *b, const char *name, const uint8_t *u, size_t length) {
    static const char kBase[] = "variable_blur_copy_base_mip_compute", kDown[] = "variable_blur_downsample_compute";
    memset(b, 0, sizeof *b);
    if (!name || !u) return 0;
    if (!strcmp(name, kBase)) {
        if (length < 28) return 0;
        b->base = 1;
        for (int k = 0; k < 2; ++k) {
            b->origin[k] = malum_pyramid_int16(u + 2 * k);
            b->size[k] = malum_pyramid_int16(u + 16 + 2 * k);
        }
        for (int k = 0; k < 4; ++k)
            b->rect[k] = malum_pyramid_int16(u + 8 + 2 * k);
        b->level = malum_pyramid_int16(u + 24);
        b->copy = !u[26];
        b->border = u[27];
        return b->rect[0] <= b->rect[2] && b->rect[1] <= b->rect[3] && b->size[0] > 1 && b->size[1] > 1 &&
               b->level >= b->copy;
    }
    for (size_t i = 0; i < sizeof kDown - 1; ++i)
        if (name[i] != kDown[i]) return 0;
    const char *const end = name + sizeof kDown - 1;
    if ((*end && strcmp(end, "_agx2")) || length < 16) return 0;
    b->from = malum_pyramid_int16(u);
    b->level = malum_pyramid_int16(u + 2);
    b->size[0] = malum_pyramid_int16(u + 4);
    b->size[1] = malum_pyramid_int16(u + 6);
    memcpy(b->step, u + 8, 8);
    return b->from >= 0 && b->level > b->from && b->size[0] > 0 && b->size[1] > 0 && malum_blur_finite(b->step, 2);
}

static inline int malum_pyramid_border(int v, int lo, int hi, int mirror) {
    if (mirror) {
        v = v < lo ? 2 * lo - v : v;
        v = v > hi ? 2 * hi - v : v;
    }
    return v < lo ? lo : v > hi ? hi : v;
}

static inline MalumRGBA malum_pyramid_pixel(const MalumPyramid *b, const MalumBlurImage *s, int x, int y) {
    x += b->origin[0];
    y += b->origin[1];
    if (!b->border && (x < b->rect[0] || x > b->rect[2] || y < b->rect[1] || y > b->rect[3])) return (MalumRGBA){0};
    return malum_blur_texel(s, malum_pyramid_border(x, b->rect[0], b->rect[2], b->border == 2),
                            malum_pyramid_border(y, b->rect[1], b->rect[3], b->border == 2));
}

// The average of 2 x 2 source pixels for the output pixels -2 .. width + 1 of row y.
static inline void malum_pyramid_row(const MalumPyramid *b, const MalumBlurImage *s, int y, int width, MalumRGBA *row) {
    for (int x = -2; x < width + 2; ++x)
        *row++ = b->base ? (malum_pyramid_pixel(b, s, 2 * x, 2 * y) + malum_pyramid_pixel(b, s, 2 * x + 1, 2 * y) +
                            malum_pyramid_pixel(b, s, 2 * x, 2 * y + 1) +
                            malum_pyramid_pixel(b, s, 2 * x + 1, 2 * y + 1)) *
                               .25f
                         : malum_pyramid_sample(s, ((float)x + .5f) * b->step[0] * (float)s->width,
                                                ((float)y + .5f) * b->step[1] * (float)s->height);
}

// 'copy' is level - 1 and 'to' is level of the output (copy: only if b->copy); 's' is other memory than both.
// 0: an image does not fit its memory, and nothing was written.
static inline int malum_pyramid_run(const MalumPyramid *b, const MalumBlurImage *s, const MalumBlurImage *copy,
                                    uint8_t *copy_out, const MalumBlurImage *to, uint8_t *out) {
    if (!malum_blur_fits(s) || !malum_blur_fits(to) || (b->copy && !malum_blur_fits(copy))) return 0;
    const int full[2] = {b->size[0] >> b->base, b->size[1] >> b->base};
    const int w = full[0] < to->width ? full[0] : to->width, h = full[1] < to->height ? full[1] : to->height;
    MalumRGBA *const rows = malloc(5 * ((size_t)w + 4) * sizeof *rows);
    if (!rows) return 0;
    for (int y = 0; b->copy && y < b->size[1] && y < copy->height; ++y)
        for (int x = 0; x < b->size[0] && x < copy->width; ++x)
            malum_blur_store(copy_out + (size_t)y * copy->pitch + (size_t)x * (copy->half ? 8 : 4), copy->half,
                             malum_pyramid_pixel(b, s, x, y), 0);
    MalumRGBA *r[5];
    for (int k = 0; k < 5; ++k) {
        r[k] = rows + (size_t)k * ((size_t)w + 4);
        if (k < 4) malum_pyramid_row(b, s, k - 2, w, r[k]);
    }
    for (int y = 0; y < h; ++y) {
        malum_pyramid_row(b, s, y + 2, w, r[4]);
        uint8_t *p = out + (size_t)y * to->pitch;
        for (int x = 2; x < w + 2; ++x, p += to->half ? 8 : 4) {
            MalumRGBA c = r[2][x] * .105469f + (r[2][x - 1] + r[2][x + 1] + r[1][x] + r[3][x]) * .0902099f +
                          (r[1][x - 1] + r[1][x + 1] + r[3][x - 1] + r[3][x + 1]) * .0770874f +
                          (r[2][x - 2] + r[2][x + 2] + r[0][x] + r[4][x]) * .0563354f;
            for (int k = 0; b->base && k < 3; ++k)
                if (c[k] > -1.00017e-4f && c[k] < 1.00017e-4f) c[k] = 0;
            malum_blur_store(p, to->half, c, 0);
        }
        MalumRGBA *const first = r[0];
        for (int k = 0; k < 4; ++k)
            r[k] = r[k + 1];
        r[4] = first;
    }
    free(rows);
    return 1;
}
