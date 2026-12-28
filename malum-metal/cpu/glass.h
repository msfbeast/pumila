#pragma once
// QuartzCore's Liquid Glass panel on the CPU, for a machine without a V3D: glass_background_cr_lph and
// glass_background_sdf_cr_lph, from their AIR in macOS 27.2.1. The panel is the blurred picture behind it, bent near the
// panel's edge and put through a colour matrix, with a shadow outside and an inner shadow and a rim of light inside.
#include "pyramid.h"
#include "supercircle.h"

enum { MALUM_GLASS_LEVELS = 16 };

typedef struct {
    float number[13];              // the floats from byte 16
    float shift[2], shadow_softness; // 'shift': where the shadow falls
    float matrix[3][4], shadow[4];
    float value[63];               // the halves, by their place in GlassBackgroundUniforms
    float bend[4];                 // how the edge's direction turns into one of the picture behind
    float pair46[2], pair51[2];
    float gain_edge, peak, luma;   // GlassBackgroundUniformsExt
    uint8_t keep_hue, fill, by_cover, solid, darker;
    float gain;
    int shape;                     // 0: outside only, -1: no shape, else a MALUM_SHAPE_ + 1
    int outline;                   // the shape the shadows have, a MALUM_SHAPE_
    float arg[12];
    MalumBlurImage behind[MALUM_GLASS_LEVELS];
    int levels;
} MalumGlass;

static inline float malum_glass_unit(float v) {
    return !(v > 0) ? 0 : v < 1 ? v : 1;
}

static inline float malum_glass_mix(float a, float b, float t) {
    return a + (b - a) * t;
}

// u: GlassBackgroundUniforms, for the "sdf" kind after 48 bytes that describe the shape. ext: the second set of them.
// 0: too short, or not numbers.
static inline int malum_glass_parse(MalumGlass *g, int sdf, const uint8_t *u, size_t length, const uint8_t *ext,
                                    size_t ext_length) {
    memset(g, 0, sizeof *g);
    g->gain = 1;
    if (!u || length < (sdf ? 288u : 240u) || !ext || ext_length < 25) return 0;
    if (sdf) {
        memcpy(g->arg, u, 48);
        if (!malum_blur_finite(g->arg, 12)) return 0;
        const int mode = (int)g->arg[2];
        g->shape = mode < 0 ? -1 : mode < 4 ? 1 + MALUM_SHAPE_RECT : mode == 4 ? 1 + MALUM_SHAPE_ROUND : 1 + MALUM_SHAPE_CORNERS;
        const int outline = (mode < 0 ? -mode : mode) | 4;
        g->outline = outline == 4 ? MALUM_SHAPE_ROUND : MALUM_SHAPE_CORNERS;
        u += 48;
    }
    memcpy(g->bend, u, 16);
    memcpy(g->number, u + 16, 48);
    memcpy(g->shift, u + 64, 8);
    memcpy(&g->shadow_softness, u + 76, 4);
    float half[80];
    for (int k = 0; k < 80; ++k)
        half[k] = malum_blur_half(u + 80 + 2 * k);
    memcpy(g->matrix, half, 48);
    for (int k = 0; k < 3; ++k)
        g->shadow[k] = half[27 + 4 * k];
    memcpy(&g->shadow[3], u + 156, 4);
    for (int k = 27; k < 39; ++k)
        g->value[k] = half[40 + k - 27];
    for (int k = 40; k < 46; ++k)
        g->value[k] = half[54 + k - 40];
    memcpy(g->pair46, half + 60, 8);
    for (int k = 47; k < 51; ++k)
        g->value[k] = half[62 + k - 47];
    memcpy(g->pair51, half + 66, 8);
    for (int k = 52; k < 62; ++k)
        g->value[k] = half[68 + k - 52];
    memcpy(&g->gain_edge, ext + 8, 4);
    memcpy(&g->peak, ext + 12, 4);
    memcpy(&g->luma, ext + 16, 4);
    g->keep_hue = ext[20];
    g->fill = ext[21];
    g->by_cover = ext[22];
    g->solid = ext[23];
    g->darker = ext[24];
    return malum_blur_finite(g->bend, 4) && malum_blur_finite(g->number, 12) && malum_blur_finite(g->shift, 2) &&
           malum_blur_finite(&g->shadow_softness, 1) && malum_blur_finite(g->matrix[0], 12) &&
           malum_blur_finite(g->shadow, 4) && malum_blur_finite(g->value, 63) && malum_blur_finite(g->pair46, 2) &&
           malum_blur_finite(g->pair51, 2) && malum_blur_finite(&g->gain_edge, 1) && malum_blur_finite(&g->luma, 1) &&
           malum_blur_finite(&g->peak, 1);
}

// The share of a softened edge at 'x' that lies outside: 1 far inside (x < -2), 0 far outside.
static inline float malum_glass_soft(float x) {
    const float e = malum_glass_unit(x * .25f + .5f) * 4 - 2, s = e * e;
    return (((.00295448f * s - .0344543f) * s + .168213f) * s - .560546f) * e + .5f;
}

// The picture behind, blurred by 'radius' texels: between the two closest levels.
static inline MalumRGBA malum_glass_behind(const MalumGlass *g, float x, float y, float radius) {
    if (g->levels < 1) return (MalumRGBA){0};
    if (radius < 2) radius = radius * .5f + 1;
    float level = radius > 1 ? __builtin_log2f(radius) : 0;
    if (!(level < (float)(g->levels - 1))) level = (float)(g->levels - 1);
    const int low = (int)level;
    const MalumBlurImage *s = &g->behind[low];
    MalumRGBA c = malum_pyramid_sample(s, x * (float)s->width, y * (float)s->height);
    const float part = level - (float)low;
    if (part > 0) {
        ++s;
        c += (malum_pyramid_sample(s, x * (float)s->width, y * (float)s->height) - c) * part;
    }
    return c;
}

static inline MalumRGBA malum_glass_floor(MalumRGBA c) { // very small colours are none
    for (int k = 0; k < 3; ++k)
        if (c[k] > -1.00017e-4f && c[k] < 1.00017e-4f) c[k] = 0;
    return c;
}

static inline MalumRGBA malum_glass_straight(MalumRGBA c) {
    c.xyz *= 1 / (c.w > 1.00017e-4f ? c.w : 1.00017e-4f);
    c.w = 1;
    return c;
}

static inline MalumRGBA malum_glass_matrix(const MalumGlass *g, MalumRGBA c) {
    if (g->luma > 0) {
        const float luma = .212646f * c.x + .715332f * c.y + .0722046f * c.z;
        const float s = malum_glass_unit(1 - luma * g->luma), k = 1 + (1 - s) * .300049f;
        c.xyz = s * luma + (c.xyz * s - s * luma) * k;
    }
    MalumRGBA o = c;
    for (int k = 0; k < 3; ++k)
        o[k] = c.x * g->matrix[k][0] + c.y * g->matrix[k][1] + c.z * g->matrix[k][2] + g->matrix[k][3];
    return o;
}

// How far the picture is bent 'distance' from the edge, and how much it is blurred there.
static inline float malum_glass_bend(float height, float slope, float distance) {
    const float t = malum_glass_unit(-distance * slope);
    return height - malum_glass_unit(__builtin_sqrtf((2 - t) * t)) * height;
}

static inline float malum_glass_radius(const MalumGlass *g, float distance) {
    float r = g->value[27];
    for (int k = 0; k < 3; ++k) {
        const float a = g->value[31 + k], b = g->value[32 + k];
        r -= g->value[28 + k] * (a == b ? distance >= a : malum_glass_unit((distance - a) / (b - a)));
    }
    return r * g->number[6];
}

// sdf: distance and normal at the pixel, 1 where there is a shape. width: change of the distance from one pixel to the
// next. outer, inner: distance and presence of the shape where the shadows of the pixel come from. x, y: place in the
// picture behind, 0 to 1. Premultiplied result; 0: nothing to draw.
static inline int malum_glass_pixel(const MalumGlass *g, const float sdf[4], float width, const float outer[2],
                                    const float inner[2], float x, float y, float out[4]) {
    const float *const v = g->value, d = sdf[0], shaped = g->shape < 0 ? 0 : 1;
    const float w = width > 1.00017e-4f ? width : 1.00017e-4f;
    const float cover = shaped * malum_glass_unit(.5f - d / w) * sdf[3];
    const float nx = sdf[1] * g->bend[0] + sdf[2] * g->bend[1], ny = sdf[1] * g->bend[2] + sdf[2] * g->bend[3];
    float light = 0, dark = 0;
    if (v[52] > 0 && shaped > 0) {
        const float at = d + v[55];
        if (at < w * .5f && !(g->by_cover ? cover >= 1 : v[52] + w * .5f <= -at)) {
            float strength = 1, end = 1 - cover;
            if (!g->by_cover) {
                const float t = 1 - malum_glass_unit(-at / v[52]);
                strength = malum_glass_mix(t != 0, t, .75f);
                end = malum_glass_unit((at + v[52]) / w + .5f);
            }
            strength *= end * malum_glass_unit(-at / w + .5f);
            const float most = 1 - v[53], angle = g->pair51[0] * sdf[1] + g->pair51[1] * sdf[2];
            for (int k = 0; k < 2; ++k) {
                const float s = strength * malum_glass_unit(((k ? -angle : angle) - v[53]) / (most > 1.00017e-4f ? most : 1.00017e-4f));
                const float below = v[54] * (1 - s) + 1;
                light += s / (below > 1.00017e-4f ? below : 1.00017e-4f);
            }
        }
    }
    if (v[49] > 0 && (cover > 0 || v[50] < 1)) {
        const float scale = 1 / (v[48] > 1.00017e-4f ? v[48] : 1.00017e-4f), at = inner[0] * scale;
        const float ring = malum_glass_unit(malum_glass_soft(at * .707032f) - malum_glass_soft((at + v[47] * scale) * .707032f));
        dark = v[49] * inner[1] * ring * malum_glass_mix(1, cover, v[50]);
    }
    MalumRGBA c = {0};
    if (cover < 1) {
        const float s = malum_glass_soft(outer[0] * g->shadow_softness) * outer[1] * v[41];
        if (cover <= 0 && s < 1.00017e-4f && light < 1.00017e-4f && dark < 1.00017e-4f) return 0;
        c = (MalumRGBA){g->shadow[0], g->shadow[1], g->shadow[2], g->shadow[3]} * s;
    }
    if (cover > 0) {
        const float bend = malum_glass_bend(g->number[0], g->number[1], d);
        MalumRGBA face = malum_glass_straight(malum_glass_floor(
            malum_glass_behind(g, x + bend * nx, y + bend * ny, malum_glass_radius(g, d + bend))));
        if (g->fill) { // the lighter or darker parts of a wider blur
            const float r = v[57], wide = r < 2 ? r * .5f + 1 : r, level = wide > 1 ? __builtin_log2f(wide) : 0;
            const float sx = level * .25f / (float)g->behind[0].width, sy = level * .25f / (float)g->behind[0].height;
            const MalumRGBA far = malum_glass_floor(malum_glass_straight(
                (malum_glass_behind(g, x + sx, y + sy, r) + malum_glass_behind(g, x - sx, y - sy, r)) * .5f));
            for (int k = 0; k < 3; ++k) {
                const float lo = face[k] < far[k] ? face[k] : far[k], hi = face[k] < far[k] ? far[k] : face[k];
                face[k] = malum_glass_mix(v[59] * lo + v[58] * hi + (1 - v[59] - v[58]) * face[k], far[k], v[60]);
            }
        }
        if (v[42] > 0) {
            const float more = malum_glass_bend(g->number[2], g->number[3], d), a = g->number[4], b = g->number[5];
            const MalumRGBA second = malum_glass_floor(
                malum_glass_behind(g, x + more * nx, y + more * ny, malum_glass_radius(g, d + more)));
            face += (second - face) * (v[42] * (a == b ? d >= a : malum_glass_unit((d - a) / (b - a))));
        }
        if (v[38] > 0) face.xyz += (malum_glass_matrix(g, face).xyz - face.xyz) * v[38];
        c += (face - c) * cover;
    }
    c *= 1 - dark;
    c.w += dark;
    if (light > 1.00017e-4f) {
        MalumRGBA back = {0};
        const float alpha = c.w;
        if (alpha < 1) {
            back = malum_glass_floor(malum_glass_straight(malum_glass_behind(g, x, y, 0)));
            MalumRGBA lit = back;
            if (v[38] > 0) {
                MalumRGBA m = malum_glass_matrix(g, back);
                for (int k = 0; g->darker && k < 3; ++k)
                    m[k] = (v[56] < 0) == (m[k] < back[k]) ? m[k] : back[k];
                lit.xyz += (m.xyz - back.xyz) * (v[38] * light);
            }
            c.xyz += lit.xyz * (1 - alpha);
        }
        c.xyz *= 1 + (3 - 2 * c.xyz) * (v[56] * light);
        c.w = alpha + (1 - alpha) * (g->solid ? (float)g->solid * light : 0);
        c.xyz -= back.xyz * (1 - c.w);
    }
    if (v[43] > 0) {
        const float a = malum_glass_unit(c.w), t = (1 - malum_glass_unit((d - v[44]) * v[45])) * v[43];
        MalumRGBA edge = c * (g->gain_edge * a / (c.w > 1.00017e-4f ? c.w : 1.00017e-4f));
        edge.w = a;
        c += (edge - c) * t;
    }
    if (g->peak > 0) {
        MalumRGBA s = c;
        const float a = c.w > 1.00017e-4f ? c.w : 1.00017e-4f;
        s.xyz /= a;
        if (g->keep_hue) {
            const float most = s.x > s.y ? s.x > s.z ? s.x : s.z : s.y > s.z ? s.y : s.z;
            if (most > g->peak) s.xyz *= g->peak / most;
        } else {
            for (int k = 0; k < 3; ++k)
                s[k] = s[k] < -.75f ? -.75f : s[k] > g->peak ? g->peak : s[k];
        }
        c.xyz = s.xyz * c.w;
    }
    c.xyz *= g->gain;
    memcpy(out, &c, 16);
    return 1;
}

// The "sdf" kind: x, y is the place in the shape, and dx, dy its change from one pixel to the next and to the next row.
static inline int malum_glass_panel(const MalumGlass *g, float x, float y, const float dx[2], const float dy[2], float u,
                                    float t, float out[4]) {
    float sdf[4] = {0}, outer[2] = {0}, inner[2] = {0}, width = 0, at[4];
    float cover = 0;
    if (g->shape > 0) {
        const int kind = g->shape - 1;
        malum_shape(kind, g->arg, x, y, sdf);
        width = __builtin_fabsf(dx[0]) + __builtin_fabsf(dx[1]) + __builtin_fabsf(dy[0]) + __builtin_fabsf(dy[1]);
        const float rim = g->value[52] + __builtin_fabsf(g->value[55]);
        if (sdf[0] > -(rim + 2 * width)) { // only there the exact width matters
            malum_shape(kind, g->arg, x + dx[0], y + dx[1], at);
            width = __builtin_fabsf(at[0] - sdf[0]);
            malum_shape(kind, g->arg, x + dy[0], y + dy[1], at);
            width += __builtin_fabsf(at[0] - sdf[0]);
        }
        cover = malum_glass_unit(.5f - sdf[0] / (width > 1.00017e-4f ? width : 1.00017e-4f));
    }
    if (cover < 1) {
        malum_shape(g->outline, g->arg, x + g->shift[0], y + g->shift[1], at);
        outer[0] = at[0];
        outer[1] = at[3];
    }
    if (g->value[49] > 0 && (cover > 0 || g->value[50] < 1)) {
        malum_shape(g->outline, g->arg, x + g->pair46[0], y + g->pair46[1], at);
        inner[0] = at[0];
        inner[1] = at[3];
    }
    return malum_glass_pixel(g, sdf, width, outer, inner, u, t, out);
}
