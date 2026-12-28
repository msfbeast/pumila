#pragma once
// Rows of RGBA16Float pictures without a detour through bytes: one onto another, one texel per pixel, and a window's
// shadow. Cortex-A53 has no half-float arithmetic, so only the conversions are in that format.
#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Clamped as malum_half_byte does: below 0 to 0; above 1, infinite or not a number to 1.
static inline int16x4_t malum_half_pixel(const uint8_t *p) {
    return vmin_s16(vmax_s16(vreinterpret_s16_u8(vld1_u8(p)), vdup_n_s16(0)), vdup_n_s16(0x3c00));
}

// over: premultiplied source over destination, else a copy. Transparent pixels leave the destination as it is.
static inline void malum_blend_half_row(const uint8_t *src, uint8_t *dst, size_t n, int over) {
    for (; n; --n, src += 8, dst += 8) {
        int16x4_t s = malum_half_pixel(src);
        const uint64_t bits = vget_lane_u64(vreinterpret_u64_s16(s), 0);
        if (over && bits >> 48 != 0x3c00) {
            if (!bits) continue;
            const float32x4_t c = vcvt_f32_f16(vreinterpret_f16_s16(s));
            const float32x4_t d = vcvt_f32_f16(vreinterpret_f16_s16(malum_half_pixel(dst)));
            const float32x4_t sum = vfmaq_f32(c, d, vsubq_f32(vdupq_n_f32(1), vdupq_laneq_f32(c, 3)));
            s = vreinterpret_s16_f16(vcvt_f16_f32(vminq_f32(sum, vdupq_n_f32(1))));
        }
        vst1_u8(dst, vreinterpret_u8_s16(s));
    }
}

// The alpha of one pixel, clamped the same way.
static inline float malum_half_alpha(const uint8_t *p) {
    int16_t bits;
    memcpy(&bits, p + 6, sizeof bits);
    bits = bits < 0 ? 0 : bits > 0x3c00 ? 0x3c00 : bits;
    __fp16 a;
    memcpy(&a, &bits, sizeof a);
    return a;
}

// A row across a filtered picture: between two of its rows, starting at texel s (0: the middle of the first).
typedef struct {
    const uint8_t *row[2];
    float down, s, step, last; // last: the last column
} MalumAlphaRow;

static inline float malum_alpha_at(const MalumAlphaRow *r, float i) {
    const float s = __builtin_fminf(__builtin_fmaxf(r->s + i * r->step, 0), r->last);
    const size_t x = (size_t)s, right = (float)x < r->last ? 8 : 0;
    const float f = s - (float)x;
    float a[2];
    for (int k = 0; k < 2; ++k) {
        const uint8_t *p = r->row[k] + x * 8;
        const float left = malum_half_alpha(p);
        a[k] = left + (malum_half_alpha(p + right) - left) * f;
    }
    return a[0] + (a[1] - a[0]) * r->down;
}

// color * shade * (1 - window): QuartzCore's "pnc". Most of the pixels lie under the opaque window and stay clear. x:
// the window's texel at the first pixel; its edges go on forever.
static inline void malum_shadow_half_row(const MalumAlphaRow *shade, const uint8_t *window, long x,
                                         long width, const float color[4], uint8_t *dst, size_t n) {
    const float32x4_t c = vld1q_f32(color);
    for (size_t i = 0; i < n; ++i, ++x, dst += 8) {
        const float hidden = malum_half_alpha(window + 8 * (x < 0 ? 0 : x < width ? x : width - 1));
        uint16x4_t out = vdup_n_u16(0);
        if (hidden < 1)
            out = vreinterpret_u16_f16(
                vcvt_f16_f32(vmulq_n_f32(c, malum_alpha_at(shade, (float)i) * (1 - hidden))));
        vst1_u8(dst, vreinterpret_u8_u16(out));
    }
}

// QuartzCore's blend "col" (function 56): the source's hue and saturation with the destination's luminosity.
static inline uint32_t malum_color_blend(uint32_t source, uint32_t under) {
    const float sa = (float)(source >> 24) / 255, da = (float)(under >> 24) / 255;
    if (sa <= 0) return under;
    float s[3], d[3], c[3], luma = 0, own = 0, low, high;
    static const float kLuma[3] = {.109985f, .589844f, .300049f}; // blue, green, red
    for (int k = 0; k < 3; ++k) {
        s[k] = (float)((source >> 8 * k) & 255) / 255;
        d[k] = (float)((under >> 8 * k) & 255) / 255;
        c[k] = s[k] / sa;
        own += kLuma[k] * c[k];
        luma += da > 0 ? kLuma[k] * d[k] / da : 0;
    }
    for (int k = 0; k < 3; ++k)
        c[k] += luma - own;
    low = c[0] < c[1] ? c[0] : c[1];
    low = low < c[2] ? low : c[2];
    high = c[0] > c[1] ? c[0] : c[1];
    high = high > c[2] ? high : c[2];
    if (low < 0 || high > 1) {
        const float room = luma < own ? luma - low : high - luma, part = luma < own ? luma : 1 - luma;
        for (int k = 0; k < 3; ++k)
            c[k] = luma + (c[k] - luma) * part / (room > 1e-4f ? room : 1e-4f);
    }
    uint32_t out = 0;
    for (int k = 0; k < 4; ++k) {
        const float v = k == 3 ? sa + da - sa * da : s[k] * (1 - da) + d[k] * (1 - sa) + c[k] * sa * da;
        out |= (uint32_t)(v <= 0 ? 0 : v >= 1 ? 255 : v * 255 + .5f) << 8 * k;
    }
    return out;
}
