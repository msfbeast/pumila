// cpu/supercircle.h's shapes and cpu/glass.h against numbers that QuartzCore's own shaders gave (their AIR from macOS
// 27.2.1, compiled for a Mac), and cpu/pyramid.h against a plain reading of its kernels.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cpu/glass.h"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
enum { SHAPES = 24, PANELS = 40, SIDE = 32, LEVELS = 6 };
static uint32_t seed;
static float rnd(float lo, float hi) { // the same numbers everywhere
    seed = seed * 1664525u + 1013904223u;
    return lo + (hi - lo) * (float)(seed >> 12) / 1048575;
}
static int pick(int n) { return (int)rnd(0, (float)n - .001f); }
static void half(uint8_t *u, int at, float v) { const _Float16 h = (_Float16)v; memcpy(u + at, &h, 2); }
static void full(uint8_t *u, int at, float v) { memcpy(u + at, &v, 4); }

// ---- the cases
typedef struct { int kind; float arg[12], x, y; } Shape;
static Shape shape_case(int i) {
    seed = 77u + (uint32_t)i;
    pick(9);
    Shape s = {i % 3, {rnd(20, 300), rnd(20, 200)}, 0, 0};
    const float least = fminf(s.arg[0], s.arg[1]);
    s.arg[4] = s.arg[7] = 1;
    if (s.kind == MALUM_SHAPE_RECT) s.arg[2] = rnd(0, least);
    if (s.kind == MALUM_SHAPE_ROUND) s.arg[8] = rnd(0, 1), s.arg[9] = rnd(0, 1), s.arg[10] = rnd(5, least);
    for (int k = 8; s.kind == MALUM_SHAPE_CORNERS && k < 12; ++k) s.arg[k] = rnd(5, least);
    s.x = (pick(2) ? 1.f : -1.f) * (s.arg[0] - rnd(-4, 25));
    s.y = (pick(2) ? 1.f : -1.f) * (s.arg[1] - rnd(-4, 25));
    return s;
}

typedef struct { uint8_t u[288], ext[28]; float x, y, gain; } Panel;
static Panel panel_case(int i) {
    Panel p = {.gain = 1};
    seed = 4000u + (uint32_t)i;
    pick(9);
    const int mode = (int[]){0, 4, 5, -1}[i % 8 == 7 ? 3 : i % 3];
    const float w = rnd(30, 120), h = rnd(30, 90), least = fminf(w, h);
    p.gain = i % 5 ? 1 : 1.25f;
    full(p.u, 0, w); full(p.u, 4, h); full(p.u, 8, (float)mode); full(p.u, 16, 1); full(p.u, 28, 1);
    for (int k = 0; k < 4; ++k) full(p.u, 32 + 4 * k, mode == 5 ? rnd(5, least) : k == 2 ? rnd(5, least) : rnd(0, 1));
    uint8_t *const g = p.u + 48;
    full(g, 0, 1 / (2 * w)); full(g, 12, 1 / (2 * h));
    full(g, 16, rnd(0, 20)); full(g, 20, rnd(.02f, .1f)); full(g, 24, rnd(0, 20)); full(g, 28, rnd(.02f, .1f));
    full(g, 32, rnd(-30, -10)); full(g, 36, rnd(-9, 0)); full(g, 40, rnd(.5f, 1.5f));
    full(g, 64, rnd(-4, 4)); full(g, 68, rnd(-8, 0)); full(g, 76, rnd(.05f, .3f));
    for (int k = 0; k < 12; ++k) half(g, 80 + 2 * k, k % 5 ? rnd(-.1f, .1f) : rnd(.6f, 1));
    full(g, 156, rnd(.2f, .8f));
    half(g, 160, rnd(2, 8)); half(g, 162, rnd(0, 2)); half(g, 164, rnd(0, 2)); half(g, 166, rnd(0, 2));
    half(g, 168, -40); half(g, 170, -20); half(g, 172, -8); half(g, 174, -1);
    half(g, 182, i % 4 ? rnd(.3f, 1) : 0); half(g, 188, rnd(.3f, 1)); half(g, 190, i % 3 ? 0 : rnd(.2f, 1));
    half(g, 192, i % 5 ? 0 : rnd(.2f, 1)); half(g, 194, rnd(-4, 0)); half(g, 196, rnd(.2f, 1));
    half(g, 200, rnd(-2, 2)); half(g, 202, rnd(-4, 0)); half(g, 204, rnd(1, 6)); half(g, 206, rnd(2, 9));
    half(g, 208, i % 2 ? rnd(.2f, .9f) : 0); half(g, 210, rnd(0, 1)); half(g, 212, .6f); half(g, 214, -.8f);
    half(g, 216, i % 3 ? rnd(1, 5) : 0); half(g, 218, rnd(0, .6f)); half(g, 220, rnd(0, 2)); half(g, 224, rnd(-.6f, .6f));
    half(g, 226, rnd(4, 16)); half(g, 228, rnd(0, .4f)); half(g, 230, rnd(0, .4f)); half(g, 232, rnd(0, .6f));
    full(p.ext, 8, rnd(.2f, 1)); full(p.ext, 12, i % 4 == 1 ? rnd(.6f, 1.2f) : 0); full(p.ext, 16, i % 4 == 2 ? rnd(.3f, 1.3f) : 0);
    for (int k = 20; k < 25; ++k) p.ext[k] = (uint8_t)pick(2);
    p.x = (pick(2) ? 1.f : -1.f) * (w - rnd(-6, 14));
    p.y = (pick(2) ? 1.f : -1.f) * (h - (i % 2 ? rnd(-6, 14) : rnd(10, h)));
    return p;
}

static _Float16 gBehind[LEVELS][SIDE * SIDE][4];
static void behind(MalumGlass *g) {
    for (int l = 0; l < LEVELS; ++l) {
        const int n = SIDE >> l;
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                const float u = ((float)x + .5f) / (float)n, v = ((float)y + .5f) / (float)n;
                const float c[4] = {u, v, .5f + .4f * sinf(9 * u + 5 * v) / (float)(l + 1), 1};
                for (int k = 0; k < 4; ++k) gBehind[l][y * n + x][k] = (_Float16)c[k];
            }
        g->behind[l] = (MalumBlurImage){(const uint8_t *)gBehind[l], sizeof gBehind[l], (size_t)n * 8, n, n, 1};
    }
    g->levels = LEVELS;
}

#ifndef MAKE_TABLES
#include "cpu_glass_expected.h"

static void shapes(void) {
    for (int i = 0; i < SHAPES; ++i) {
        const Shape s = shape_case(i);
        float o[4];
        malum_shape(s.kind, s.arg, s.x, s.y, o);
        for (int k = 0; k < 4; ++k)
            if (!(fabsf(o[k] - kShapes[i][k]) < (k ? .004f : .04f))) {
                printf("shape %d value %d: %g, expected %g\n", i, k, (double)o[k], (double)kShapes[i][k]);
                exit(1);
            }
    }
}

static void panels(void) {
    int drawn = 0;
    for (int i = 0; i < PANELS; ++i) {
        const Panel p = panel_case(i);
        MalumGlass g;
        CHECK(malum_glass_parse(&g, 1, p.u, sizeof p.u, p.ext, sizeof p.ext));
        behind(&g);
        g.gain = p.gain;
        float w, h, o[4] = {0};
        memcpy(&w, p.u, 4);
        memcpy(&h, p.u + 4, 4);
        const float dx[2] = {1, 0}, dy[2] = {0, 1};
        drawn += malum_glass_panel(&g, p.x, p.y, dx, dy, p.x / (2 * w) + .5f, p.y / (2 * h) + .5f, o);
        for (int k = 0; k < 4; ++k)
            if (!(fabsf(o[k] - kPanels[i][k]) < .02f)) {
                printf("panel %d value %d: %g, expected %g\n", i, k, (double)o[k], (double)kPanels[i][k]);
                exit(1);
            }
    }
    CHECK(drawn > PANELS / 2);
    Panel p = panel_case(0);
    MalumGlass g;
    CHECK(!malum_glass_parse(&g, 1, p.u, 287, p.ext, 28) && !malum_glass_parse(&g, 1, p.u, 288, NULL, 0));
    full(p.u, 48 + 16, NAN);
    CHECK(!malum_glass_parse(&g, 1, p.u, 288, p.ext, 28));
}

// ---- the smaller copies
typedef struct { MalumBlurImage i; _Float16 *px; } Picture;
static Picture picture(int w, int h) {
    Picture p = {{0}, malloc((size_t)w * (size_t)h * 8)};
    CHECK(p.px);
    for (int k = 0; k < w * h * 4; ++k) p.px[k] = (_Float16)rnd(0, 1);
    p.i = (MalumBlurImage){(const uint8_t *)p.px, (size_t)w * (size_t)h * 8, (size_t)w * 8, w, h, 1};
    return p;
}
static int fold(int v, int lo, int hi, int border) {
    if (border == 2 && v < lo) v = 2 * lo - v;
    if (border == 2 && v > hi) v = 2 * hi - v;
    return v < lo ? lo : v > hi ? hi : v;
}
typedef struct { int ox, oy, x0, y0, x1, y1, border; } Area;
static double texel(const Picture *p, const Area *a, int x, int y, int c) {
    x += a->ox; y += a->oy;
    if (!a->border && (x < a->x0 || x > a->x1 || y < a->y0 || y > a->y1)) return 0;
    return (double)p->px[(fold(y, a->y0, a->y1, a->border) * p->i.width + fold(x, a->x0, a->x1, a->border)) * 4 + c];
}
static double thirteen(const Picture *p, const Area *a, int x, int y, int c) {
    double sum = 0;
    for (int j = -2; j < 3; ++j)
        for (int i = -2; i < 3; ++i) {
            const int far = abs(i) + abs(j);
            if (far > 2) continue;
            double q = 0;
            for (int k = 0; k < 4; ++k) q += texel(p, a, 2 * (x + i) + (k & 1), 2 * (y + j) + (k >> 1), c) / 4;
            sum += q * (far == 0 ? .105469 : far == 1 ? .0902099 : i && j ? .0770874 : .0563354);
        }
    return sum;
}
static void same(const Picture *p, const Picture *s, const Area *a, int w, int h) {
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c)
                CHECK(fabs((double)p->px[(y * p->i.width + x) * 4 + c] - thirteen(s, a, x, y, c)) < 2e-3);
}
static void put16(uint8_t *u, int at, int v) { const int16_t s = (int16_t)v; memcpy(u + at, &s, 2); }

static void pyramid(void) {
    seed = 5;
    for (int turn = 0; turn < 12; ++turn) {
        const Area a = {3, 2, 3 + turn % 3, 2, 50, 40, turn % 3};
        const int w = 40 + 2 * (turn % 4), h = 34;
        Picture s = picture(64, 48), copy = picture(w, h), to = picture(w / 2, h / 2);
        uint8_t u[32] = {0};
        put16(u, 0, a.ox); put16(u, 2, a.oy); put16(u, 8, a.x0); put16(u, 10, a.y0); put16(u, 12, a.x1); put16(u, 14, a.y1);
        put16(u, 16, w); put16(u, 18, h); put16(u, 20, w / 2); put16(u, 22, h / 2); put16(u, 24, 1);
        u[27] = (uint8_t)a.border;
        MalumPyramid b;
        CHECK(malum_pyramid_parse(&b, "variable_blur_copy_base_mip_compute", u, sizeof u) && b.base && b.copy && b.level == 1);
        CHECK(malum_pyramid_run(&b, &s.i, &copy.i, (uint8_t *)copy.px, &to.i, (uint8_t *)to.px));
        for (int k = 0; k < w * h * 4; ++k)
            CHECK(fabs((double)copy.px[k] - texel(&s, &a, k / 4 % w, k / 4 / w, k % 4)) < 1e-3);
        same(&to, &s, &a, w / 2, h / 2);

        // the next level, from the one just made; its size is halved without a rest, so each sample lies between four texels
        Picture next = picture(w / 4, h / 4);
        const Area whole = {0, 0, 0, 0, w / 2 - 1, h / 2 - 1, 1};
        uint8_t d[16] = {0};
        put16(d, 0, 1); put16(d, 2, 2); put16(d, 4, w / 4); put16(d, 6, h / 4);
        full(d, 8, 2 / (float)(w / 2)); full(d, 12, 2 / (float)(h / 2));
        CHECK(malum_pyramid_parse(&b, turn & 1 ? "variable_blur_downsample_compute" : "variable_blur_downsample_compute_agx2", d, 16));
        CHECK(!b.base && b.from == 1 && b.level == 2);
        CHECK(malum_pyramid_run(&b, &to.i, NULL, NULL, &next.i, (uint8_t *)next.px));
        same(&next, &to, &whole, w / 4, h / 4);

        CHECK(!malum_pyramid_parse(&b, "variable_blur_downsample_computes", d, 16) && !malum_pyramid_parse(&b, "variable", d, 16));
        CHECK(!malum_pyramid_parse(&b, "variable_blur_downsample_compute", d, 15));
        s.i.length = s.i.pitch * 10; // cut short
        CHECK(malum_pyramid_parse(&b, "variable_blur_copy_base_mip_compute", u, sizeof u));
        CHECK(!malum_pyramid_run(&b, &s.i, &copy.i, (uint8_t *)copy.px, &to.i, (uint8_t *)to.px));
        free(s.px); free(copy.px); free(to.px); free(next.px);
    }
}

static void capture(void) {
    seed = 6;
    Picture s = picture(60, 40), to = picture(24, 20);
    uint8_t u[84] = {0};
    const int32_t head[4] = {2, 3, 1, 1}, bounds[4] = {4, 5, 20, 18};
    const float place[8] = {10.5f, 6.5f, 2, 1, 0, 0, 40, 40};
    memcpy(u, head, 16);
    memcpy(u + 16, place, 32);
    memcpy(u + 48, bounds, 16);
    _Float16 *was = malloc(24 * 20 * 8);
    CHECK(was);
    memcpy(was, to.px, 24 * 20 * 8);
    MalumCapture c;
    CHECK(malum_capture_parse(&c, u, sizeof u) && !malum_capture_parse(&c, u, 83) && malum_capture_parse(&c, u, 84));
    CHECK(malum_capture_run(&c, &s.i, &to.i, (uint8_t *)to.px, 64, 14));
    for (int y = 0; y < 20; ++y)
        for (int x = 0; x < 24; ++x)
            for (int k = 0; k < 4; ++k) {
                double want = 0;
                if (x < 2 || y < 3 || y >= 17) want = (double)was[(y * 24 + x) * 4 + k];
                else if (x >= 4 && x < 20 && y >= 5) want = (double)s.px[((6 + y) * 60 + (int)fminf(10 + 2 * (float)x, 39.5f)) * 4 + k];
                // the last column is clamped to 40, halfway between two texels
                if (x >= 4 && x < 20 && y >= 5 && y < 17 && 10.5f + 2 * (float)x > 40)
                    want = ((double)s.px[((6 + y) * 60 + 39) * 4 + k] + (double)s.px[((6 + y) * 60 + 40) * 4 + k]) / 2;
                CHECK(fabs((double)to.px[(y * 24 + x) * 4 + k] - want) < 1e-3);
            }
    u[8] = 2; // several pictures are not known here
    CHECK(!malum_capture_parse(&c, u, sizeof u));
    free(was); free(s.px); free(to.px);
}

int main(void) {
    shapes();
    panels();
    pyramid();
    capture();
    return 0;
}
#endif
