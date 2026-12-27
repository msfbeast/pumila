#pragma once
// QuartzCore's compute blurs on the CPU, for a machine without a V3D: blur_copy_compute, narrow_blur_N_compute and
// downsample_N_compute, with or without "_final". The same sums as MFWS_OP_CS_BLUR in compositor/mfws.c. They make
// the shadow of a window.
#include "../integral.h"

typedef struct {
    const uint8_t *base;
    size_t length, pitch;
    int width, height, half; // half: RGBA16Float, otherwise BGRA8
} MalumBlurImage;

typedef struct {
    int copy, pairs, downsample; // exactly one is set
    int divide_alpha, outside, over;
    float offset[16], weight[8], scale;
    float step[2], origin[2]; // source texel = (pixel + 0.5) * step + origin
    int32_t inside[4];        // x0, y0, x1, y1
} MalumBlur;

static inline float malum_blur_half(const uint8_t *p) {
    _Float16 h;
    __builtin_memcpy(&h, p, sizeof h);
    return (float)h;
}

static inline int malum_blur_finite(const float *v, int n) {
    for (int i = 0; i < n; ++i)
        if (!(v[i] > -1e6f && v[i] < 1e6f)) return 0;
    return 1;
}

// The kernel's name and its arguments (buffer 0). 0: not one of these kernels, or arguments that make no sense.
static inline int malum_blur_parse(MalumBlur *b, const char *name, const uint8_t *u, size_t length) {
    static const char kBlur[] = "narrow_blur_", kDown[] = "downsample_", kCopy[] = "blur_copy_compute";
    memset(b, 0, sizeof(*b));
    if (!name || !u || length < 184) return 0;
    size_t i = 0;
    while (kCopy[i] && name[i] == kCopy[i]) ++i;
    if (!kCopy[i] && !name[i]) {
        b->copy = 1;
    } else {
        const char *at = NULL;
        for (int k = 0; k < 2 && !at; ++k) {
            const char *prefix = k ? kDown : kBlur;
            for (i = 0; prefix[i] && name[i] == prefix[i]; ++i) {}
            if (!prefix[i]) at = name + i;
        }
        if (!at) return 0;
        const int down = name[0] == 'd';
        int n = 0;
        while (*at >= '0' && *at <= '9' && n <= 64) n = n * 10 + (*at++ - '0');
        static const char kEnd[] = "_compute", kFinal[] = "_final";
        for (i = 0; kEnd[i]; ++i)
            if (at[i] != kEnd[i]) return 0;
        at += i;
        if (*at) {
            for (i = 0; kFinal[i]; ++i)
                if (at[i] != kFinal[i]) return 0;
            if (at[i]) return 0;
            b->over = 1; // if the arguments ask for it, below
        }
        if (n > 64 || n < (down ? 2 : 3)) return 0;
        if (down) b->downsample = n;
        else b->pairs = (n + 1) / 4 > 8 ? 8 : (n + 1) / 4;
    }
    float to_unit[2], bias[2], quad[4], size[2];
    uint32_t blend;
    memcpy(b->offset, u, 64);
    memcpy(b->weight, u + 64, 32);
    memcpy(b->inside, u + 96, 16);
    const float divide = malum_blur_half(u + 116), scale = malum_blur_half(u + 118);
    memcpy(to_unit, u + 120, 8);
    memcpy(bias, u + 128, 8);
    memcpy(quad, u + 144, 16);
    memcpy(size, u + 160, 8);
    b->outside = u[176] != 0;
    memcpy(&blend, u + 180, 4);
    b->over = b->over && blend == 3;
    b->divide_alpha = b->pairs && divide != 0 && malum_blur_finite(&divide, 1);
    b->scale = scale != 0 && malum_blur_finite(&scale, 1) ? scale : 1;
    for (int k = 0; k < 2; ++k) {
        b->step[k] = to_unit[k] * quad[k] * size[k];
        b->origin[k] = (bias[k] * quad[k] + quad[2 + k]) * size[k];
    }
    return malum_blur_finite(b->step, 2) && malum_blur_finite(b->origin, 2) &&
           (!b->pairs || (malum_blur_finite(b->offset, 2 * b->pairs) && malum_blur_finite(b->weight, b->pairs)));
}

// Zero outside the image.
static inline MalumRGBA malum_blur_texel(const MalumBlurImage *s, int x, int y) {
    if (x < 0 || y < 0 || x >= s->width || y >= s->height) return (MalumRGBA){0};
    const uint8_t *p = s->base + (size_t)y * s->pitch + (size_t)x * (s->half ? 8 : 4);
    return s->half ? malum_finite_half_pixel(p) : malum_bgra_pixel(p);
}

static inline int malum_blur_floor(float v) {
    const int i = (int)v;
    return i - (v < (float)i);
}

static inline MalumRGBA malum_blur_sample(const MalumBlurImage *s, float x, float y) {
    x -= .5f;
    y -= .5f;
    const int x0 = malum_blur_floor(x), y0 = malum_blur_floor(y);
    const float fx = x - (float)x0, fy = y - (float)y0;
    MalumRGBA sum = malum_blur_texel(s, x0, y0) * ((1 - fx) * (1 - fy));
    if (fx > 0) sum += malum_blur_texel(s, x0 + 1, y0) * (fx * (1 - fy));
    if (fy > 0) sum += malum_blur_texel(s, x0, y0 + 1) * ((1 - fx) * fy);
    if (fx > 0 && fy > 0) sum += malum_blur_texel(s, x0 + 1, y0 + 1) * (fx * fy);
    return sum;
}

static inline void malum_blur_store(uint8_t *p, int half, MalumRGBA c, int over) {
    if (over) {
        const float a = c.w < 0 ? 0 : c.w > 1 ? 1 : c.w;
        c += (half ? malum_finite_half_pixel(p) : malum_bgra_pixel(p)) * (1 - a);
    }
    if (half) {
        typedef _Float16 Half __attribute__((ext_vector_type(4)));
        const Half h = __builtin_convertvector(c, Half);
        __builtin_memcpy(p, &h, sizeof h);
        return;
    }
    const float v[4] = {c.z, c.y, c.x, c.w};
    for (int k = 0; k < 4; ++k)
        p[k] = !(v[k] > 0) ? 0 : v[k] >= 1 ? 255 : (uint8_t)(v[k] * 255 + .5f);
}

static inline int malum_blur_fits(const MalumBlurImage *i) {
    const size_t row = i->width > 0 ? (size_t)i->width * (i->half ? 8 : 4) : 0;
    return i->base && row && i->height > 0 && i->pitch >= row && i->length >= row &&
           (size_t)(i->height - 1) <= (i->length - row) / i->pitch;
}

// 0: an image does not fit its memory, and nothing was written. 'to' and 's' are different memory.
static inline int malum_blur_run(const MalumBlur *b, const MalumBlurImage *s, const MalumBlurImage *to, uint8_t *out) {
    if (!malum_blur_fits(s) || !malum_blur_fits(to)) return 0;
    const int n = b->downsample;
    for (int y = 0; y < to->height; ++y) {
        uint8_t *p = out + (size_t)y * to->pitch;
        const float cy = ((float)y + .5f) * b->step[1] + b->origin[1];
        for (int x = 0; x < to->width; ++x, p += to->half ? 8 : 4) {
            const float cx = ((float)x + .5f) * b->step[0] + b->origin[0];
            const int inside = x >= b->inside[0] && x < b->inside[2] && y >= b->inside[1] && y < b->inside[3];
            MalumRGBA c = {0};
            if (!inside || b->copy) {
                if (inside || b->outside) c = malum_blur_sample(s, cx, cy);
            } else if (n) {
                const int x0 = malum_blur_floor(cx + .5f - .5f * (float)n);
                const int y0 = malum_blur_floor(cy + .5f - .5f * (float)n);
                for (int j = 0; j < n; ++j)
                    for (int i = 0; i < n; ++i) c += malum_blur_texel(s, x0 + i, y0 + j);
                c *= 1 / (float)(n * n);
            } else {
                for (int k = 0; k < b->pairs; ++k) {
                    const float ox = b->offset[2 * k], oy = b->offset[2 * k + 1];
                    c += (malum_blur_sample(s, cx - ox, cy - oy) + malum_blur_sample(s, cx + ox, cy + oy)) *
                         b->weight[k];
                }
                if (b->divide_alpha) c *= 1 / (c.w > .001f ? c.w : .001f);
                c.xyz *= b->scale;
            }
            malum_blur_store(p, to->half, c, b->over);
        }
    }
    return 1;
}
