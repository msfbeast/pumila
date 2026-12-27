#pragma once
// QuartzCore's window outline on the CPU, for a machine without a V3D: brim_init_lph, brim_jump_lph and
// brim_outline_lph, from their AIR in macOS 27.2.1. The first two find, for the pixels near an edge of the picture,
// the closest edge pixel; the third draws the picture with its border and rim. So the third is also the draw that
// puts the window on the screen: without it only the shadow around the window is there.
#include "../pixels.h"

typedef struct {
    const uint8_t *base, *alpha; // alpha: the second plane of a two-plane surface
    size_t length, pitch, alpha_length, alpha_pitch, format;
    int width, height;
} MalumBrimImage;

typedef struct { // BrimOutlineUniforms, 32 bytes of halves
    float rim[4], border[4], rim_width, border_width, rim_soft, border_soft, threshold, offset;
} MalumBrimStyle;

static inline float malum_brim_half(const uint8_t *p) {
    _Float16 h;
    memcpy(&h, p, sizeof h);
    return (float)h;
}

static inline int malum_brim_finite(float v) {
    return v > -1e30f && v < 1e30f;
}

static inline int malum_brim_style(MalumBrimStyle *s, const uint8_t *u, size_t length) {
    if (!u || length < 28) return 0;
    float v[14];
    for (int i = 0; i < 14; ++i) {
        v[i] = malum_brim_half(u + 2 * i);
        if (!malum_brim_finite(v[i])) return 0;
    }
    memcpy(s, v, sizeof v);
    return 1;
}

// The index of the closest edge pixel: two unsigned integers.
static inline size_t malum_brim_index_size(size_t format) {
    return format == 63 ? 4 : format == 103 ? 8 : 0; // RG16Uint, RG32Uint
}

static inline int malum_brim_fits(const MalumBrimImage *t, size_t pixel) {
    const size_t row = t->width > 0 ? (size_t)t->width * pixel : 0;
    return t->base && row && t->height > 0 && t->pitch >= row && t->length >= row &&
           (size_t)(t->height - 1) <= (t->length - row) / t->pitch;
}

// Zero outside, as a read outside a texture gives.
static inline void malum_brim_index(const MalumBrimImage *t, int64_t x, int64_t y, uint32_t out[2]) {
    out[0] = out[1] = 0;
    if (x < 0 || y < 0 || x >= t->width || y >= t->height) return;
    const uint8_t *row = t->base + (size_t)y * t->pitch;
    if (t->format == 103) {
        memcpy(out, row + 8 * x, 8);
    } else {
        uint16_t v[2];
        memcpy(v, row + 4 * x, sizeof v);
        out[0] = v[0];
        out[1] = v[1];
    }
}

static inline void malum_brim_store(uint8_t *p, size_t format, const uint32_t v[2]) {
    if (format == 103) {
        memcpy(p, v, 8);
    } else {
        const uint16_t h[2] = {(uint16_t)v[0], (uint16_t)v[1]};
        memcpy(p, h, sizeof h);
    }
}

static inline void malum_brim_pixel(const MalumBrimImage *t, int64_t x, int64_t y, float out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (x < 0 || y < 0 || x >= t->width || y >= t->height) return;
    const uint8_t *row = t->base + (size_t)y * t->pitch;
    if (t->format == 115) {
        for (int k = 0; k < 4; ++k) out[k] = malum_brim_half(row + 8 * x + 2 * k);
        return;
    }
    const size_t at = (size_t)y * t->alpha_pitch;
    const uint8_t *alpha = t->alpha && at + (size_t)t->width <= t->alpha_length ? t->alpha + at : NULL;
    const uint32_t c = malum_read_alpha(row, alpha, (size_t)x, t->format);
    out[0] = (float)((c >> 16) & 255) / 255;
    out[1] = (float)((c >> 8) & 255) / 255;
    out[2] = (float)(c & 255) / 255;
    out[3] = (float)(c >> 24) / 255;
}

static inline float malum_brim_alpha(const MalumBrimImage *t, int64_t x, int64_t y) {
    float c[4];
    malum_brim_pixel(t, x, y, c);
    return c[3];
}

// The texel a normalized coordinate falls in; the shaders' sampler is nearest, and zero outside.
static inline int64_t malum_brim_texel(float coordinate, int size) {
    const float v = coordinate * (float)size;
    return v >= 0 && v < (float)size ? (int64_t)v : -1;
}

// brim_init: an edge pixel (inside, with a neighbour outside) is its own closest edge. x, y: the target's pixel.
static inline void malum_brim_init(const MalumBrimImage *picture, float threshold, float u, float v, int x, int y,
                                   uint32_t out[2]) {
    out[0] = out[1] = 0;
    const int64_t tx = malum_brim_texel(u, picture->width), ty = malum_brim_texel(v, picture->height);
    if (tx < 0 || ty < 0 || !(malum_brim_alpha(picture, tx, ty) > threshold)) return;
    if (malum_brim_alpha(picture, tx - 1, ty) <= threshold || malum_brim_alpha(picture, tx + 1, ty) <= threshold ||
        malum_brim_alpha(picture, tx, ty - 1) <= threshold || malum_brim_alpha(picture, tx, ty + 1) <= threshold) {
        out[0] = (uint32_t)x;
        out[1] = (uint32_t)y;
    }
}

static inline float malum_brim_distance(float dx, float dy) {
    return __builtin_sqrtf(dx * dx + dy * dy);
}

// brim_jump: the closest of the edges that nine pixels 'jump' apart know of. An edge pixel's own coverage counts.
static inline void malum_brim_jump(const MalumBrimImage *index, const MalumBrimImage *picture, float u, float v,
                                   int x, int y, uint32_t jump, uint32_t offset, float threshold, uint32_t out[2]) {
    float best = __builtin_inff();
    int inside = -1;
    out[0] = out[1] = 0;
    for (int i = -1; i < 2; ++i)
        for (int j = -1; j < 2; ++j) {
            uint32_t at[2];
            malum_brim_index(index, x + i * (int64_t)jump, y + j * (int64_t)jump, at);
            if (!at[0]) continue;
            if (inside < 0)
                inside = malum_brim_alpha(picture, malum_brim_texel(u, picture->width),
                                          malum_brim_texel(v, picture->height)) > threshold;
            const float edge = malum_brim_alpha(picture, (int64_t)at[0] - offset, (int64_t)at[1] - offset);
            const float d = (inside ? edge : 1 - edge) +
                            malum_brim_distance((float)x - (float)at[0], (float)y - (float)at[1]);
            if (d < best) {
                best = (float)(_Float16)d;
                out[0] = at[0];
                out[1] = at[1];
            }
        }
}

static inline float malum_brim_saturate(float v) {
    return !(v > 0) ? 0 : v < 1 ? v : 1;
}

// Coverage of a band of this width. d: the distance; shifted: the distance from the band's far side.
static inline float malum_brim_band(float shifted, float d, float width, int soft) {
    if (!soft) return malum_brim_saturate(1.2f - shifted + width);
    width += 1.1f;
    const float h = malum_brim_saturate(malum_brim_saturate((d - 1.1f) / width) * .5f + .5f) * 4 - 2, q = h * h;
    const float p = ((2.95448e-3f * q - 3.44543e-2f) * q + .168213f) * q - .560546f;
    return malum_brim_saturate(1.2f - shifted + width) * 2 * (p * h + .5f);
}

// brim_outline. u, v: where the pixel is in the index texture; s, t: in the picture. Premultiplied, as the picture is.
static inline void malum_brim_outline(const MalumBrimImage *index, const MalumBrimImage *picture,
                                      const MalumBrimStyle *style, float u, float v, float s, float t, float gain,
                                      float out[4]) {
    const float px = __builtin_floorf(u * (float)index->width), py = __builtin_floorf(v * (float)index->height);
    uint32_t at[2] = {0, 0};
    if (malum_brim_finite(px) && malum_brim_finite(py) && px < 1e9f && py < 1e9f)
        malum_brim_index(index, px > 0 ? (int64_t)px : 0, py > 0 ? (int64_t)py : 0, at);
    malum_brim_pixel(picture, malum_brim_texel(s, picture->width), malum_brim_texel(t, picture->height), out);
    if (at[0]) {
        const int inside = out[3] > style->threshold;
        const float ex = (float)at[0] - style->offset, ey = (float)at[1] - style->offset;
        const float edge = malum_brim_alpha(picture, ex > 0 ? (int64_t)ex : 0, ey > 0 ? (int64_t)ey : 0);
        const float d = (inside ? edge : 1 - edge) + malum_brim_distance(px - (float)at[0], py - (float)at[1]);
        const float rim = malum_brim_band(inside ? d + style->rim_width - 1.1f : d, d, style->rim_width,
                                          style->rim_soft != 0);
        const float border = malum_brim_band(d, d, style->border_width, style->border_soft != 0);
        const float under = 1 - border * style->border[3], over = inside && !(d < 1.1f) ? 1 : out[3];
        for (int k = 0; k < 4; ++k) out[k] = out[k] * under + border * style->border[k] * over;
        const float rest = 1 - out[3];
        for (int k = 0; k < 4; ++k) out[k] += rim * style->rim[k] * rest;
    }
    for (int k = 0; k < 3; ++k) out[k] *= gain;
}
