#pragma once
// QuartzCore's window outline on the CPU, for a machine without a V3D: brim_init_lph, brim_jump_lph and
// brim_outline_lph, from their AIR in macOS 27.2.1. The first two find, for the pixels near an edge of the picture,
// the closest edge pixel; the third draws the picture with its border and rim. So the third is also the draw that
// puts the window on the screen: without it only the shadow around the window is there.
#include "../pixels.h"
#include "blend.h"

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
        for (int k = 0; k < 4; ++k)
            out[k] = malum_brim_half(row + 8 * x + 2 * k);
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

// brim_init: an edge pixel (inside, with a neighbour outside) is its own closest edge. x, y: the target's pixel; tx, ty:
// the picture's.
static inline void malum_brim_init_at(const MalumBrimImage *picture, float threshold, int64_t tx, int64_t ty,
                                      int x, int y, uint32_t out[2]) {
    out[0] = out[1] = 0;
    if (tx < 0 || ty < 0 || tx >= picture->width || ty >= picture->height) return;
    if (!(malum_brim_alpha(picture, tx, ty) > threshold)) return;
    if (malum_brim_alpha(picture, tx - 1, ty) <= threshold ||
        malum_brim_alpha(picture, tx + 1, ty) <= threshold ||
        malum_brim_alpha(picture, tx, ty - 1) <= threshold ||
        malum_brim_alpha(picture, tx, ty + 1) <= threshold) {
        out[0] = (uint32_t)x;
        out[1] = (uint32_t)y;
    }
}

static inline void malum_brim_init(const MalumBrimImage *picture, float threshold, float u, float v, int x,
                                   int y, uint32_t out[2]) {
    malum_brim_init_at(picture, threshold, malum_brim_texel(u, picture->width),
                       malum_brim_texel(v, picture->height), x, y, out);
}

// Are eight pixels from p all outside, or all inside with every neighbour? Then none is an edge. limit: the threshold's
// bits. Halves of zero and more compare like their bits, and what isn't a number makes no edge either way.
static inline int malum_brim_no_edge(const uint8_t *p, size_t pitch, int16_t limit) {
    const int16x8_t here = vld4q_s16((const int16_t *)p).val[3];
    if (vmaxvq_s16(here) <= limit) return 1;
    const int16x8_t up = vld4q_s16((const int16_t *)(p - pitch)).val[3];
    const int16x8_t down = vld4q_s16((const int16_t *)(p + pitch)).val[3];
    int16_t side[2];
    memcpy(side, p - 2, 2);
    memcpy(side + 1, p + 8 * 8 + 6, 2);
    return vminvq_s16(vminq_s16(here, vminq_s16(up, down))) > limit && side[0] > limit && side[1] > limit;
}

// A row of brim_init, one texel per pixel. dst: the target's pixel x, y.
static inline void malum_brim_init_row(const MalumBrimImage *picture, float threshold, int64_t tx, int64_t ty,
                                       int x, int y, int n, uint8_t *dst, size_t format) {
    const size_t unit = malum_brim_index_size(format);
    const _Float16 half = (_Float16)threshold;
    int16_t limit;
    memcpy(&limit, &half, sizeof limit);
    const int fast = picture->format == 115 && threshold >= 0 && limit < 0x7c00 && (float)half == threshold &&
                     ty > 0 && ty + 1 < picture->height;
    for (int i = 0; i < n; i += 8) {
        const int m = n - i < 8 ? n - i : 8;
        if (fast && m == 8 && tx + i > 0 && tx + i + 8 < picture->width &&
            malum_brim_no_edge(picture->base + (size_t)ty * picture->pitch + 8 * (size_t)(tx + i),
                               picture->pitch, limit)) {
            memset(dst + (size_t)i * unit, 0, 8 * unit);
            continue;
        }
        for (int k = i; k < i + m; ++k) {
            uint32_t at[2];
            malum_brim_init_at(picture, threshold, tx + k, ty, x + k, y, at);
            malum_brim_store(dst + (size_t)k * unit, format, at);
        }
    }
}

static inline float malum_brim_distance(float dx, float dy) {
    return __builtin_sqrtf(dx * dx + dy * dy);
}

// brim_jump: the closest of the edges that nine pixels 'jump' apart know of. An edge pixel's own coverage counts.
static inline void malum_brim_jump_at(const MalumBrimImage *index, const MalumBrimImage *picture, int64_t tx,
                                      int64_t ty, int x, int y, uint32_t jump, uint32_t offset,
                                      float threshold, uint32_t out[2]) {
    float best = __builtin_inff();
    int inside = -1;
    out[0] = out[1] = 0;
    for (int i = -1; i < 2; ++i)
        for (int j = -1; j < 2; ++j) {
            uint32_t at[2];
            malum_brim_index(index, x + i * (int64_t)jump, y + j * (int64_t)jump, at);
            if (!at[0]) continue;
            if (inside < 0) inside = malum_brim_alpha(picture, tx, ty) > threshold;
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

static inline void malum_brim_jump(const MalumBrimImage *index, const MalumBrimImage *picture, float u,
                                   float v, int x, int y, uint32_t jump, uint32_t offset, float threshold,
                                   uint32_t out[2]) {
    malum_brim_jump_at(index, picture, malum_brim_texel(u, picture->width),
                       malum_brim_texel(v, picture->height), x, y, jump, offset, threshold, out);
}

// Does none of eight RG16Uint pixels from x, y know an edge? They must lie inside the index texture.
static inline uint32x4_t malum_brim_known(const MalumBrimImage *index, int64_t x, int64_t y) {
    const uint8_t *p = index->base + (size_t)y * index->pitch + 4 * (size_t)x;
    const uint32x4_t any =
        vorrq_u32(vreinterpretq_u32_u8(vld1q_u8(p)), vreinterpretq_u32_u8(vld1q_u8(p + 16)));
    return vandq_u32(any, vdupq_n_u32(0xffff)); // only the first number says so
}

// A row of brim_jump, one texel of the picture per pixel. dst: the target's pixel x, y.
static inline void malum_brim_jump_row(const MalumBrimImage *index, const MalumBrimImage *picture, int64_t tx,
                                       int64_t ty, int x, int y, uint32_t jump, uint32_t offset,
                                       float threshold, int n, uint8_t *dst, size_t format) {
    const size_t unit = malum_brim_index_size(format);
    const int64_t far = jump;
    for (int i = 0; i < n; i += 8) {
        const int m = n - i < 8 ? n - i : 8;
        const int64_t left = (int64_t)x + i;
        if (index->format == 63 && m == 8 && left >= far && left + 8 + far <= index->width) {
            uint32x4_t any = vdupq_n_u32(0);
            for (int64_t row = y - far, k = 0; k < 3; ++k, row += far)
                if (row >= 0 && row < index->height)
                    any = vorrq_u32(vorrq_u32(any, malum_brim_known(index, left, row)),
                                    vorrq_u32(malum_brim_known(index, left - far, row),
                                              malum_brim_known(index, left + far, row)));
            if (!vmaxvq_u32(any)) {
                memset(dst + (size_t)i * unit, 0, 8 * unit);
                continue;
            }
        }
        for (int k = i; k < i + m; ++k) {
            uint32_t at[2];
            malum_brim_jump_at(index, picture, tx + k, ty, x + k, y, jump, offset, threshold, at);
            malum_brim_store(dst + (size_t)k * unit, format, at);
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
    const float h = malum_brim_saturate(malum_brim_saturate((d - 1.1f) / width) * .5f + .5f) * 4 - 2,
                q = h * h;
    const float p = ((2.95448e-3f * q - 3.44543e-2f) * q + .168213f) * q - .560546f;
    return malum_brim_saturate(1.2f - shifted + width) * 2 * (p * h + .5f);
}

// brim_outline. px, py: the pixel of the index texture; tx, ty: of the picture. Premultiplied, as the picture is.
static inline void malum_brim_outline_at(const MalumBrimImage *index, const MalumBrimImage *picture,
                                         const MalumBrimStyle *style, float px, float py, int64_t tx,
                                         int64_t ty, float gain, float out[4]) {
    uint32_t at[2] = {0, 0};
    if (malum_brim_finite(px) && malum_brim_finite(py) && px < 1e9f && py < 1e9f)
        malum_brim_index(index, px > 0 ? (int64_t)px : 0, py > 0 ? (int64_t)py : 0, at);
    malum_brim_pixel(picture, tx, ty, out);
    if (at[0]) {
        const int inside = out[3] > style->threshold;
        const float ex = (float)at[0] - style->offset, ey = (float)at[1] - style->offset;
        const float edge = malum_brim_alpha(picture, ex > 0 ? (int64_t)ex : 0, ey > 0 ? (int64_t)ey : 0);
        const float d =
            (inside ? edge : 1 - edge) + malum_brim_distance(px - (float)at[0], py - (float)at[1]);
        const float rim = malum_brim_band(inside ? d + style->rim_width - 1.1f : d, d, style->rim_width,
                                          style->rim_soft != 0);
        const float border = malum_brim_band(d, d, style->border_width, style->border_soft != 0);
        const float under = 1 - border * style->border[3], over = inside && !(d < 1.1f) ? 1 : out[3];
        for (int k = 0; k < 4; ++k)
            out[k] = out[k] * under + border * style->border[k] * over;
        const float rest = 1 - out[3];
        for (int k = 0; k < 4; ++k)
            out[k] += rim * style->rim[k] * rest;
    }
    for (int k = 0; k < 3; ++k)
        out[k] *= gain;
}

// The same from normalized coordinates: u, v in the index texture; s, t in the picture.
static inline void malum_brim_outline(const MalumBrimImage *index, const MalumBrimImage *picture,
                                      const MalumBrimStyle *style, float u, float v, float s, float t,
                                      float gain, float out[4]) {
    malum_brim_outline_at(index, picture, style, __builtin_floorf(u * (float)index->width),
                          __builtin_floorf(v * (float)index->height), malum_brim_texel(s, picture->width),
                          malum_brim_texel(t, picture->height), gain, out);
}

// A row of brim_outline without gain, one texel of both per pixel, from an RG16Uint index and an RGBA16Float picture
// onto RGBA16Float. Away from the edges the picture is drawn as it is.
static inline void malum_brim_outline_row(const MalumBrimImage *index, const MalumBrimImage *picture,
                                          const MalumBrimStyle *style, int64_t px, int64_t py, int64_t tx,
                                          int64_t ty, int n, uint8_t *dst, int over) {
    const int rows = py >= 0 && py < index->height && ty >= 0 && ty < picture->height;
    for (int i = 0; i < n; i += 8, px += 8, tx += 8, dst += 64) {
        const size_t m = (size_t)(n - i < 8 ? n - i : 8);
        if (rows && m == 8 && px >= 0 && px + 8 <= index->width && tx >= 0 && tx + 8 <= picture->width &&
            !vmaxvq_u32(malum_brim_known(index, px, py))) {
            malum_blend_half_row(picture->base + (size_t)ty * picture->pitch + 8 * (size_t)tx, dst, 8, over);
            continue;
        }
        uint8_t part[8 * 8];
        for (size_t k = 0; k < m; ++k) {
            float c[4];
            malum_brim_outline_at(index, picture, style, (float)(px + (int64_t)k), (float)py, tx + (int64_t)k,
                                  ty, 1, c);
            vst1_u8(part + 8 * k, vreinterpret_u8_f16(vcvt_f16_f32(vld1q_f32(c))));
        }
        malum_blend_half_row(part, dst, m, over);
    }
}
