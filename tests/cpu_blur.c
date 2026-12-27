// malum-metal/cpu/blur.h against a plain reading of MFWS_OP_CS_BLUR (compositor/mfws.c), and its refusals.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "cpu/blur.h"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static float rnd(float lo, float hi) { return lo + (hi - lo) * (float)rand() / (float)RAND_MAX; }

struct args { float off[16], w[8]; int32_t rc[4]; float div, scale, f6[2], f7[2], f8[4], f9[2]; int outside; uint32_t blend; };

static void pack(uint8_t u[184], const struct args *a) {
    memset(u, 0xa5, 184);
    const _Float16 h[2] = {(_Float16)a->div, (_Float16)a->scale};
    memcpy(u, a->off, 64); memcpy(u + 64, a->w, 32); memcpy(u + 96, a->rc, 16); memcpy(u + 116, h, 4);
    memcpy(u + 120, a->f6, 8); memcpy(u + 128, a->f7, 8); memcpy(u + 144, a->f8, 16); memcpy(u + 160, a->f9, 8);
    u[176] = (uint8_t)a->outside; memcpy(u + 180, &a->blend, 4);
}

static void texel(const MalumBlurImage *s, long x, long y, double o[4]) {
    o[0] = o[1] = o[2] = o[3] = 0;
    if (x < 0 || y < 0 || x >= s->width || y >= s->height) return;
    const uint8_t *p = s->base + y * (long)s->pitch + x * (s->half ? 8 : 4);
    if (s->half) {
        _Float16 h[4]; memcpy(h, p, 8);
        for (int k = 0; k < 4; ++k) o[k] = (double)h[k];
    } else {
        o[0] = p[2] / 255.0; o[1] = p[1] / 255.0; o[2] = p[0] / 255.0; o[3] = p[3] / 255.0;
    }
}
static void bilinear(const MalumBlurImage *s, double x, double y, double o[4]) {
    x -= .5; y -= .5;
    const double fx = x - floor(x), fy = y - floor(y);
    o[0] = o[1] = o[2] = o[3] = 0;
    for (int q = 0; q < 4; ++q) {
        double t[4];
        texel(s, (long)floor(x) + (q & 1), (long)floor(y) + (q >> 1), t);
        for (int k = 0; k < 4; ++k) o[k] += t[k] * (q & 1 ? fx : 1 - fx) * (q >> 1 ? fy : 1 - fy);
    }
}
// kind 0 copy, 1 narrow blur, 2 downsample; n: the number in the name
static void expected(const struct args *a, int kind, int n, const MalumBlurImage *s, int x, int y, double o[4]) {
    const double cx = (((x + .5) * a->f6[0] + a->f7[0]) * a->f8[0] + a->f8[2]) * a->f9[0];
    const double cy = (((y + .5) * a->f6[1] + a->f7[1]) * a->f8[1] + a->f8[3]) * a->f9[1];
    const int in = x >= a->rc[0] && y >= a->rc[1] && x < a->rc[2] && y < a->rc[3];
    o[0] = o[1] = o[2] = o[3] = 0;
    if (!in || !kind) { if (in || a->outside) bilinear(s, cx, cy, o); return; }
    double t[4];
    if (kind == 2) {
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                texel(s, (long)floor(cx + .5 - n / 2.0) + i, (long)floor(cy + .5 - n / 2.0) + j, t);
                for (int k = 0; k < 4; ++k) o[k] += t[k] / (n * n);
            }
        return;
    }
    int pairs = (n + 1) / 4; if (pairs > 8) pairs = 8;
    for (int p = 0; p < 2 * pairs; ++p) {
        const double sign = p & 1 ? 1 : -1;
        bilinear(s, cx + sign * a->off[p / 2 * 2], cy + sign * a->off[p / 2 * 2 + 1], t);
        for (int k = 0; k < 4; ++k) o[k] += t[k] * a->w[p / 2];
    }
    if (a->div != 0) { const double al = o[3] > .001 ? o[3] : .001; for (int k = 0; k < 4; ++k) o[k] /= al; }
    const double scale = a->scale == 0 ? 1 : (double)(_Float16)a->scale;
    for (int k = 0; k < 3; ++k) o[k] *= scale;
}

static void random_image(MalumBlurImage *i, int half, uint8_t **mem) {
    i->half = half; i->width = 1 + rand() % 40; i->height = 1 + rand() % 30;
    i->pitch = (size_t)i->width * (half ? 8 : 4) + (size_t)(rand() % 3) * 16;
    i->length = i->pitch * (size_t)(i->height - 1) + (size_t)i->width * (half ? 8 : 4);
    *mem = malloc(i->length); // exact: the sanitizer sees any byte outside
    for (size_t k = 0; k < i->length; ++k) (*mem)[k] = (uint8_t)rand();
    if (half)
        for (size_t k = 0; k + 1 < i->length; k += 2) { const _Float16 h = (_Float16)rnd(0, 1.5f); memcpy(*mem + k, &h, 2); }
    i->base = *mem;
}

static void against_the_shader(void) {
    static const struct { const char *name; int kind, n, final; } kernels[] = {
        {"blur_copy_compute", 0, 1, 0},       {"narrow_blur_3_compute", 1, 3, 0},   {"narrow_blur_11_compute", 1, 11, 0},
        {"narrow_blur_23_compute", 1, 23, 0}, {"narrow_blur_31_compute", 1, 31, 0}, {"narrow_blur_12_compute_final", 1, 12, 1},
        {"downsample_2_compute", 2, 2, 0},    {"downsample_3_compute", 2, 3, 0},    {"downsample_4_compute", 2, 4, 0},
        {"downsample_8_compute", 2, 8, 0},    {"downsample_4_compute_final", 2, 4, 1}};
    for (int round = 0; round < 1100; ++round) {
        const int which = round % (int)(sizeof kernels / sizeof *kernels);
        struct args a = {.div = rand() & 1, .scale = rand() % 3 ? rnd(.5f, 2) : 0, .outside = rand() & 1, .blend = rand() & 1 ? 3 : 0};
        MalumBlurImage s, d; uint8_t *sm, *dm;
        random_image(&s, rand() & 1, &sm); random_image(&d, rand() & 1, &dm);
        for (int k = 0; k < 16; ++k) a.off[k] = rnd(-4, 4);
        for (int k = 0; k < 8; ++k) a.w[k] = rnd(0, .3f);
        for (int k = 0; k < 2; ++k) {
            const int size = k ? d.height : d.width;
            a.f6[k] = 1 / (float)size; a.f7[k] = rnd(-.1f, .1f); a.f8[k] = rnd(.7f, 1.2f);
            a.f8[2 + k] = rnd(-.2f, .2f); a.f9[k] = (float)(k ? s.height : s.width);
            a.rc[k] = rand() % 6 - 2; a.rc[2 + k] = size - rand() % 6 + 2;
        }
        uint8_t u[184]; pack(u, &a);
        MalumBlur b;
        CHECK(malum_blur_parse(&b, kernels[which].name, u, sizeof u));
        uint8_t *before = malloc(d.length); memcpy(before, dm, d.length);
        MalumBlurImage was = d; was.base = before;
        CHECK(malum_blur_run(&b, &s, &d, dm));
        for (int y = 0; y < d.height; ++y) {
            for (int x = 0; x < d.width; ++x) {
                double want[4], got[4], old[4];
                expected(&a, kernels[which].kind, kernels[which].n, &s, x, y, want);
                texel(&d, x, y, got); texel(&was, x, y, old);
                if (kernels[which].final && a.blend == 3) {
                    const double al = fmin(fmax(want[3], 0), 1);
                    for (int k = 0; k < 4; ++k) want[k] += old[k] * (1 - al);
                }
                // A pixel whose texel edge falls between float and double may differ in a whole-texel choice.
                const double cx = (((x + .5) * a.f6[0] + a.f7[0]) * a.f8[0] + a.f8[2]) * a.f9[0] + (kernels[which].n & 1) * .5;
                const double cy = (((y + .5) * a.f6[1] + a.f7[1]) * a.f8[1] + a.f8[3]) * a.f9[1] + (kernels[which].n & 1) * .5;
                if (kernels[which].kind == 2 && (fabs(cx + .5 - rint(cx + .5)) < 1e-4 || fabs(cy + .5 - rint(cy + .5)) < 1e-4)) continue;
                for (int k = 0; k < 4; ++k) {
                    const double e = d.half ? want[k] : fmin(fmax(want[k], 0), 1);
                    if (fabs(got[k] - e) > (d.half ? 2e-3 * (1 + fabs(e)) : .5 / 255 + 1e-3)) {
                        printf("%s round %d (%d,%d)[%d]: %g, expected %g\n", kernels[which].name, round, x, y, k, got[k], e);
                        exit(1);
                    }
                }
            }
            if (y + 1 < d.height) { // the padding between rows is not ours
                const size_t row = (size_t)d.width * (d.half ? 8 : 4), at = (size_t)y * d.pitch + row;
                CHECK(!memcmp(dm + at, before + at, d.pitch - row));
            }
        }
        free(before); free(sm); free(dm);
    }
}

static void refusals(void) {
    struct args a = {.w = {.5f}, .rc = {0, 0, 4, 4}, .f6 = {.25f, .25f}, .f8 = {1, 1}, .f9 = {4, 4}};
    uint8_t u[184]; pack(u, &a);
    MalumBlur b;
    static const char *const no[] = {"", "narrow_blur_", "narrow_blur_x_compute", "narrow_blur_11", "narrow_blur_2_compute",
        "narrow_blur_65_compute", "narrow_blur_99999999999_compute", "narrow_blur_11_compute_finals", "narrow_blur_11_compute_fin",
        "downsample_1_compute", "downsample_4_frag_lph", "downsample_blur_4_frag_lph", "blur_copy_compute2", "blur_copy",
        "variable_blur_downsample_compute", "Kbds_TimgXh_Isrc", "compute_clear"};
    for (size_t i = 0; i < sizeof no / sizeof *no; ++i) CHECK(!malum_blur_parse(&b, no[i], u, sizeof u));
    CHECK(!malum_blur_parse(&b, NULL, u, sizeof u) && !malum_blur_parse(&b, "blur_copy_compute", NULL, 184));
    CHECK(!malum_blur_parse(&b, "narrow_blur_11_compute", u, 183));
    a.f8[0] = NAN; pack(u, &a); CHECK(!malum_blur_parse(&b, "downsample_4_compute", u, sizeof u));
    a.f8[0] = 1; a.off[3] = INFINITY; pack(u, &a);
    CHECK(!malum_blur_parse(&b, "narrow_blur_11_compute", u, sizeof u) && malum_blur_parse(&b, "narrow_blur_3_compute", u, sizeof u));
    uint8_t s[64], d[64]; memset(s, 1, 64); memset(d, 7, 64);
    const MalumBlurImage good = {s, 64, 16, 4, 4, 0}, out = {d, 64, 16, 4, 4, 0};
    MalumBlurImage bad[] = {good, good, good, good, good, good};
    bad[0].length = 63; bad[1].pitch = 15; bad[2].width = 0; bad[3].height = -1; bad[4].half = 1; bad[5].length = 15;
    for (int i = 0; i < 6; ++i) CHECK(!malum_blur_run(&b, &bad[i], &out, d));
    for (int i = 0; i < 64; ++i) CHECK(d[i] == 7);
}

// The two steps the Language Chooser's window needs, at its sizes: an opaque window gives an opaque shadow
// that fades out at the edge.
static void window_shadow(void) {
    enum { W = 832, H = 576, w = 256, h = 192 };
    _Float16 *window = calloc(W * H, 8), *small = calloc(w * h, 8), *shadow = calloc(w * h, 8);
    for (int y = 100; y < 476; ++y) for (int x = 100; x < 732; ++x) window[4 * (y * W + x) + 3] = 1;
    const MalumBlurImage a = {(uint8_t *)window, W * H * 8, W * 8, W, H, 1}, c = {(uint8_t *)small, w * h * 8, w * 8, w, h, 1},
                         e = {(uint8_t *)shadow, w * h * 8, w * 8, w, h, 1};
    struct args down = {.rc = {0, 0, w, h}, .f6 = {1.f / w, 1.f / h}, .f8 = {4.f * w / W, 4.f * h / H}, .f9 = {W, H}};
    struct args blur = {.off = {.7f, 0, 2.5f, 0, 4.5f, 0}, .w = {.3f, .15f, .05f}, .rc = {0, 0, w, h},
                        .f6 = {1.f / w, 1.f / h}, .f8 = {1, 1}, .f9 = {w, h}};
    uint8_t u[184]; MalumBlur b;
    const clock_t t = clock();
    pack(u, &down); CHECK(malum_blur_parse(&b, "downsample_4_compute", u, sizeof u) && malum_blur_run(&b, &a, &c, (uint8_t *)small));
    pack(u, &blur); CHECK(malum_blur_parse(&b, "narrow_blur_11_compute", u, sizeof u) && malum_blur_run(&b, &c, &e, (uint8_t *)shadow));
    printf("shadow of an 832x576 window: %.1f ms\n", 1e3 * (double)(clock() - t) / CLOCKS_PER_SEC);
    const _Float16 *row = shadow + 4 * 72 * w;
    CHECK(fabs((double)row[4 * 100 + 3] - 1) < 2e-3 && row[4 * 5 + 3] == 0 && row[4 * 200 + 3] == 0);
    for (int x = 15; x < 35; ++x) CHECK(row[4 * x + 7] >= row[4 * x + 3]);
    CHECK(row[4 * 25 + 3] > .3f && row[4 * 25 + 3] < .7f);
    free(window); free(small); free(shadow);
}

int main(void) {
    srand(27);
    against_the_shader();
    refusals();
    window_shadow();
    puts("CPU blur matches the shader");
}
