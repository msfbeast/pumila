// The window steps of the Metal plug-in without a GPU: cpu/brim.h and cpu/supercircle.h against a plain reading of
// QuartzCore's AIR, cpu/clear.h, the marks of stale textures, a desktop drawn by the plug-in's own rasteriser on two
// surfaces in turn, with a window and a moving pointer, and half-float images and shadows against the exact sum.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned long NSUInteger;
#define MFWS_MIP_FOUR 3
#include "integral.h"
#include "stale_marks.h"
#include "vblur_window.h"
#include "cpu/blend.h"
#include "cpu/brim.h"
#include "cpu/clear.h"
#include "cpu/supercircle.h"
#include "cpu/glass.h"
#include "plugin/raster_pixels.inc"
#include "plugin/raster_effects.inc"
#include "plugin/raster_triangle.inc"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static float rnd(float lo, float hi) { return lo + (hi - lo) * (float)rand() / (float)RAND_MAX; }
static double h16(double v) { return (double)(_Float16)v; }
static double sat(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

// ---- the three outline shaders, instruction by instruction, in double
typedef struct { int w, h; float px[40][48][4]; } Pic;
typedef struct { int w, h; uint32_t at[48][56][2]; } Idx;
static double pa(const Pic *p, long x, long y) { return x < 0 || y < 0 || x >= p->w || y >= p->h ? 0 : (double)p->px[y][x][3]; }
static void ref_init(const Pic *p, double thr, long tx, long ty, int x, int y, uint32_t o[2]) {
    const double l = pa(p, tx - 1, ty), r = pa(p, tx + 1, ty), u = pa(p, tx, ty - 1), d = pa(p, tx, ty + 1);
    const int edge = fmin(fmin(l, r), fmin(u, d)) <= thr && pa(p, tx, ty) > thr;
    o[0] = edge ? (uint32_t)x : 0; o[1] = edge ? (uint32_t)y : 0;
}
static void ref_jump(const Idx *in, const Pic *p, long tx, long ty, uint32_t x, uint32_t y, uint32_t jump, uint32_t off,
                     double thr, uint32_t o[2]) {
    double best = INFINITY; uint32_t bx = x, by = y;
    for (int a = -1; a < 2; ++a) for (int b = -1; b < 2; ++b) {
        const uint32_t sx = x + (uint32_t)a * jump, sy = y + (uint32_t)b * jump;
        if (sx >= (uint32_t)in->w || sy >= (uint32_t)in->h || !in->at[sy][sx][0]) continue;
        const uint32_t *e = in->at[sy][sx];
        const double c = pa(p, (long)e[0] - (long)off, (long)e[1] - (long)off);
        const double d = (pa(p, tx, ty) > thr ? c : 1 - c) + hypot((double)x - e[0], (double)y - e[1]);
        if ((float)d < (float)best) { best = h16((float)d); bx = e[0]; by = e[1]; }
    }
    o[0] = isinf(best) ? 0 : bx; o[1] = isinf(best) ? 0 : by;
}
static double cost(const Pic *p, const uint32_t e[2], long tx, long ty, int x, int y, uint32_t off, double thr) {
    const double c = pa(p, (long)e[0] - (long)off, (long)e[1] - (long)off);
    return (pa(p, tx, ty) > thr ? c : 1 - c) + hypot(x - (double)e[0], y - (double)e[1]);
}
static double ref_band(double a, double b, double w, int soft) {
    if (!soft) return sat(1.2 - a + w);
    w += 1.1;
    const double x = sat(sat((b - 1.1) / w) * .5 + .5) * 4 - 2, q = x * x;
    double p = 2.95448e-3 * q - 3.44543e-2; p = p * q + .168213; p = p * q - .560546; p = p * x + .5;
    return sat(1.2 - a + w) * 2 * p;
}
static void ref_outline(const Idx *in, const Pic *p, const MalumBrimStyle *s, long ix, long iy, long tx, long ty,
                        double gain, double o[4]) {
    for (int k = 0; k < 4; ++k) o[k] = tx < 0 || ty < 0 || tx >= p->w || ty >= p->h ? 0 : (double)p->px[ty][tx][k];
    const uint32_t *e = in->at[iy][ix];
    if (e[0]) {
        const int inside = o[3] > (double)s->threshold;
        const double c = pa(p, (long)fmax(0, e[0] - (double)s->offset), (long)fmax(0, e[1] - (double)s->offset));
        const double d = (inside ? c : 1 - c) + hypot((double)ix - e[0], (double)iy - e[1]);
        const double rim = ref_band(d + (inside ? (double)s->rim_width - 1.1 : 0), d, (double)s->rim_width, s->rim_soft != 0);
        const double bor = ref_band(d, d, (double)s->border_width, s->border_soft != 0), a = o[3];
        double sum[4];
        for (int k = 0; k < 4; ++k)
            sum[k] = o[k] * (1 - bor * (double)s->border[3]) + bor * (double)s->border[k] * (!inside || d < 1.1 ? a : 1);
        for (int k = 0; k < 4; ++k) o[k] = sum[k] + rim * (double)s->rim[k] * (1 - sum[3]);
    }
    for (int k = 0; k < 3; ++k) o[k] *= gain;
}

static long brim(void) {
    static Pic p; static Idx in; static uint8_t ps[40 * 48 * 8]; static uint8_t is[48 * 56 * 8];
    long n = 0;
    for (int round = 0; round < 60; ++round) {
        p.w = 20 + rand() % 28; p.h = 20 + rand() % 20; in.w = p.w + 8; in.h = p.h + 8;
        const int half = round & 1, wide = (round >> 1) & 1;
        const float radius = rnd(4, 12);
        for (int y = 0; y < p.h; ++y) for (int x = 0; x < p.w; ++x) {
            const double qx = fabs(x + .5 - p.w / 2.0) - p.w / 2.0 + 3 + (double)radius, qy = fabs(y + .5 - p.h / 2.0) - p.h / 2.0 + 3 + (double)radius;
            const double a = round % 5 ? sat(.5 - (hypot(fmax(qx, 0), fmax(qy, 0)) - (double)radius)) : (double)rnd(0, 1);
            for (int k = 0; k < 4; ++k) {
                const double v = k == 3 ? a : a * (double)rnd(0, 1); const int b = (int)(v * 255 + .5);
                p.px[y][x][k] = half ? (float)(_Float16)v : (float)b / 255;
                if (half) { const _Float16 h = (_Float16)v; memcpy(ps + (y * p.w + x) * 8 + 2 * k, &h, 2); }
                else ps[(y * p.w + x) * 4 + (k == 3 ? 3 : 2 - k)] = (uint8_t)b;
            }
        }
        const size_t iu = wide ? 8 : 4;
        const MalumBrimImage pic = {ps, NULL, (size_t)(p.w * p.h) * (half ? 8 : 4), (size_t)p.w * (half ? 8 : 4), 0, 0, half ? 115 : 80, p.w, p.h};
        const MalumBrimImage idx = {is, NULL, (size_t)(in.w * in.h) * iu, (size_t)in.w * iu, 0, 0, wide ? 103 : 63, in.w, in.h};
        CHECK(malum_brim_fits(&pic, malum_bpp(pic.format)) && malum_brim_fits(&idx, malum_brim_index_size(idx.format)));
        const float thr = (float)(_Float16)rnd(0, .6f); const uint32_t off = 4;
        static Idx out;
        for (int pass = 0; pass < 4; ++pass) { // init, then jumps of 4, 2, 1
            const uint32_t jump = 8u >> pass; out.w = in.w; out.h = in.h;
            for (int y = 0; y < in.h; ++y) for (int x = 0; x < in.w; ++x) {
                uint32_t a[2], b[2]; const long tx = x - (long)off, ty = y - (long)off;
                const float u = ((float)tx + .5f) / (float)p.w, v = ((float)ty + .5f) / (float)p.h;
                const long rx = tx < 0 || tx >= p.w ? -9 : tx, ry = ty < 0 || ty >= p.h ? -9 : ty;
                if (!pass) { malum_brim_init(&pic, thr, u, v, x, y, a); ref_init(&p, (double)thr, rx, ry, x, y, b); }
                else { malum_brim_jump(&idx, &pic, u, v, x, y, jump, off, thr, a);
                       ref_jump(&in, &p, rx, ry, (uint32_t)x, (uint32_t)y, jump, off, (double)thr, b); }
                if (a[0] != b[0] || a[1] != b[1]) { // only two edges at the same distance may differ, by the rounding to half
                    CHECK(pass && a[0] && b[0] && fabs(cost(&p, a, tx, ty, x, y, off, (double)thr) - cost(&p, b, tx, ty, x, y, off, (double)thr)) < .02);
                }
                memcpy(out.at[y][x], a, 8); ++n;
            }
            in = out;
            for (int y = 0; y < in.h; ++y) for (int x = 0; x < in.w; ++x)
                malum_brim_store(is + ((size_t)y * (size_t)in.w + (size_t)x) * iu, idx.format, in.at[y][x]);
        }
        _Float16 hs[16] = {0};
        for (int k = 0; k < 8; ++k) hs[k] = (_Float16)rnd(0, .8f);
        hs[8] = (_Float16)rnd(0, 3); hs[9] = (_Float16)rnd(0, 3); hs[10] = rand() & 1; hs[11] = rand() & 1; hs[12] = (_Float16)thr; hs[13] = off;
        MalumBrimStyle s; CHECK(malum_brim_style(&s, (uint8_t *)hs, 32) && !malum_brim_style(&s, (uint8_t *)hs, 27));
        CHECK(malum_brim_style(&s, (uint8_t *)hs, 32) && s.offset == 4 && s.rim_width == (float)hs[8] && s.border[3] == (float)hs[7]);
        const float gain = round % 3 ? 1 : 1.5f;
        for (int y = 0; y < in.h; ++y) for (int x = 0; x < in.w; ++x) {
            float a[4]; double b[4]; const long tx = x - (long)off, ty = y - (long)off;
            malum_brim_outline(&idx, &pic, &s, ((float)x + .5f) / (float)in.w, ((float)y + .5f) / (float)in.h,
                               ((float)tx + .5f) / (float)p.w, ((float)ty + .5f) / (float)p.h, gain, a);
            ref_outline(&in, &p, &s, x, y, tx, ty, (double)gain, b);
            for (int k = 0; k < 4; ++k) CHECK(fabs((double)a[k] - b[k]) < 2e-3);
            ++n;
        }
    }
    return n;
}

// ---- the continuous corner
static double ref_sup(double x, double y, const float k[2]) {
    x = fabs(x); y = fabs(y);
    const double m = fmax(x, y), r = m == 0 ? 0 : sat(fmin(x, y) / m);
    double t = 3.15601 - r * .926054; t = t * r - 3.64122; t = t * r + 1.26803; t = t * r + .268531;
    const double a = hypot(x, y) + 1 - 1 / (1 - r * r * t);
    const double b = hypot(fmax(0, x * 1.5286649465560913 - .528665), fmax(0, y * 1.5286649465560913 - .528665)) * .6541655659675598 + .3458344340324402;
    return a + (b - a) * (double)(y > x ? k[0] : k[1]) - 1;
}
static void corner(void) {
    for (int i = 0; i < 200000; ++i) {
        const float k[2] = {rnd(0, 1), rnd(0, 1)}, x = rnd(-1.3f, 1.3f), y = rnd(-1.3f, 1.3f);
        CHECK(fabs((double)malum_supercircle_field(x, y, k) - ref_sup((double)x, (double)y, k)) < 2e-3);
        const float c = malum_supercircle(x, y, .05f, .05f, k); CHECK(c >= 0 && c <= 1);
        if (fabsf(x) < .5f && fabsf(y) < .5f) CHECK(c == 1);
        if (fabsf(x) > 1.1f || fabsf(y) > 1.1f || (fabsf(x) > .95f && fabsf(y) > .95f)) CHECK(c == 0);
    }
}

// ---- clears and marks
static void clears(void) {
    static const size_t formats[] = {1, 10, 11, 30, 31, 63, 70, 71, 80, 81, 90, 94, 103, 110, 115, 550, 551, 552, 553, 554, 555};
    for (size_t f = 0; f < sizeof formats / sizeof *formats; ++f)
        for (int part = 0; part < 2; ++part) for (int color = 0; color < 3; ++color) {
            const size_t w = 13, h = 7, unit = malum_bpp(formats[f]), pitch = w * unit + 5; uint8_t m[7 * (13 * 8 + 5)], was[sizeof m], plane[7 * 16];
            memset(m, 0xa7, sizeof m); memset(plane, 0x55, sizeof plane); memcpy(was, m, sizeof m);
            const int two = formats[f] == 550;
            const float c[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 1}, {1, .2f, .6f, 1}};
            const MalumClearTarget t = {m, two ? plane : NULL, h * pitch, pitch, two ? sizeof plane : 0, two ? 16 : 0, formats[f], w, h};
            const int ok = malum_clear_run(&t, part ? 5 : 999, part ? 3 : 999, c[color]);
            const int integer = formats[f] == 63 || formats[f] == 103;
            CHECK(ok == !(integer && color)); // a colour has no meaning there; zero has
            if (!ok) { CHECK(!memcmp(m, was, sizeof m)); continue; }
            for (size_t y = 0; y < h; ++y) for (size_t x = 0; x < w; ++x) {
                const uint8_t *q = m + y * pitch + x * unit;
                if (part && (x >= 5 || y >= 3)) { for (size_t i = 0; i < unit; ++i) CHECK(q[i] == 0xa7); continue; }
                if (two) CHECK(plane[y * 16 + x] == (color ? 255 : 0));
                if (integer) { for (size_t i = 0; i < unit; ++i) CHECK(!q[i]); continue; }
                const uint32_t got = malum_read_alpha(m + y * pitch, two ? plane + y * 16 : NULL, x, formats[f]);
                const int want[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 255}, {255, 51, 153, 255}};
                if (unit == 1) CHECK((got >> 24) == (uint32_t)(formats[f] == 1 ? want[color][3] : want[color][0]));
                else if (unit == 2) CHECK((got & 255) == (uint32_t)want[color][0] && got >> 24 == (uint32_t)want[color][1]);
                else for (int k = 0; k < 3; ++k) CHECK(abs((int)((got >> (16 - 8 * k)) & 255) - want[color][k]) <= 1);
            }
            for (size_t y = 0; y + 1 < h; ++y) for (int i = 0; i < 5; ++i) CHECK(m[y * pitch + w * unit + (size_t)i] == 0xa7);
        }
    uint8_t m[64]; const float zero[4] = {0};
    CHECK(!malum_clear_run(&(MalumClearTarget){m, NULL, 63, 16, 0, 0, 80, 4, 4}, 4, 4, zero)); // memory too short
    CHECK(!malum_clear_run(&(MalumClearTarget){m, NULL, 64, 16, 0, 0, 500, 4, 4}, 4, 4, zero)); // Y'CbCr
    CHECK(!malum_clear_run(&(MalumClearTarget){NULL, NULL, 64, 16, 0, 0, 80, 4, 4}, 4, 4, zero));

    static char mem[64];
    rv_cs_mark(NULL, 1); CHECK(!rv_cs_dirty(NULL));
    rv_cs_mark(mem, 1); rv_cs_mark(mem, 1); CHECK(rv_cs_dirty(mem) && !rv_cs_dirty(mem + 1));
    rv_cs_mark(mem, 0); CHECK(!rv_cs_dirty(mem)); // one overwrite ends it, however often it was marked
    for (int i = 0; i < 25; ++i) rv_cs_mark(mem + i, 1);
    CHECK(!rv_cs_dirty(mem)); // the oldest gave way
    for (int i = 1; i < 25; ++i) { CHECK(rv_cs_dirty(mem + i)); rv_cs_mark(mem + i, 0); }
    for (int i = 0; i < 25; ++i) CHECK(!rv_cs_dirty(mem + i));
}

// ---- a desktop
enum { W = 160, H = 120, WW = 64, WH = 48, TW = 96, TH = 80, OFF = 16, WX = 30, WY = 24 };
typedef struct { uint32_t *px; int w, h; } Image;
typedef struct { int x0, y0, x1, y1; } Rect;
static RvRaster onto(Image d, NSUInteger pf, size_t unit, Rect c) {
    RvRaster r; memset(&r, 0, sizeof r);
    r.dst = (uint8_t *)d.px; r.dstPitch = (size_t)d.w * unit; r.dstLen = r.dstPitch * (size_t)d.h; r.dstW = d.w; r.dstH = d.h;
    r.dstPf = pf; r.wmask = 15; r.sRGB = r.sA = 1; r.dRGB = r.dA = 5;
    r.clipX0 = c.x0 < 0 ? 0 : c.x0; r.clipY0 = c.y0 < 0 ? 0 : c.y0; r.clipX1 = c.x1 > d.w ? d.w : c.x1; r.clipY1 = c.y1 > d.h ? d.h : c.y1;
    return r;
}
static RvTex from(Image s, int normalized) {
    return (RvTex){.base = (uint8_t *)s.px, .pitch = (size_t)s.w * 4, .len = (size_t)(s.w * s.h) * 4, .w = s.w, .h = s.h, .pf = 80, .normalized = normalized, .linear = 1};
}
static uint64_t quad(RvRaster *r, Rect d, const float t0[4], const float t1[4], float color, float alpha) {
    RvVert v[4];
    for (int i = 0; i < 4; ++i) {
        const int right = i & 1, low = i >> 1;
        v[i] = (RvVert){(float)(right ? d.x1 : d.x0), (float)(low ? d.y1 : d.y0), t0[right ? 2 : 0], t0[low ? 3 : 1], t1[right ? 2 : 0], t1[low ? 3 : 1], color, color, color, alpha};
    }
    r->pixels = 0;
    rv_raster_tri(r, &v[0], &v[1], &v[2]); rv_raster_tri(r, &v[1], &v[2], &v[3]);
    return r->pixels;
}
static const float kUnit[4] = {0, 0, 1, 1};
static uint32_t pattern(int x, int y) { return 0xff000000u | (uint32_t)(x * 7 + y * 3) % 256 << 16 | (uint32_t)(x ^ y) % 256 << 8 | (uint32_t)(y * 11) % 256; }
static uint32_t app[WW * WH], shade[TW * TH], whole[TW * TH], wall[W * H], arrow[12 * 16];

// The passes WindowServer makes for a window: edges, jumps, shadow around the shape, then the window with its border.
static void window(void) {
    static uint32_t a[TW * TH], b[TW * TH];
    const Image pic = {app, WW, WH}, out = {whole, TW, TH};
    const Rect all = {0, 0, TW, TH};
    const float in[4] = {-(float)OFF / WW, -(float)OFF / WH, (float)(TW - OFF) / WW, (float)(TH - OFF) / WH};
    MalumBrimImage picture = {(uint8_t *)app, NULL, sizeof app, WW * 4, 0, 0, 80, WW, WH};
    uint32_t *to = a, *last = NULL;
    for (int pass = 0; pass < 3; ++pass) {
        RvRaster r = onto((Image){to, TW, TH}, 63, 4, all);
        r.fs = pass ? RV_FS_BRIM_JUMP : RV_FS_BRIM_INIT; r.brimPicture = picture; r.brimStyle.threshold = .5f; r.brimStyle.offset = OFF; r.brimJump = 3 - (uint32_t)pass;
        if (last) r.brimIndex = (MalumBrimImage){(uint8_t *)last, NULL, sizeof a, TW * 4, 0, 0, 63, TW, TH};
        CHECK(quad(&r, all, pass ? kUnit : in, in, 1, 1) == TW * TH);
        last = to; to = to == a ? b : a;
    }
    const float none[4] = {0};
    CHECK(malum_clear_run(&(MalumClearTarget){(uint8_t *)whole, NULL, sizeof whole, TW * 4, 0, 0, 80, TW, TH}, TW, TH, none));
    RvRaster r = onto(out, 80, 4, all);
    r.fs = RV_FS_QC; r.qcOp = RV_OP_PNC; r.qcIn0 = r.qcIn1 = RV_IN_SRC; r.t0 = from((Image){shade, TW, TH}, 1); r.t1 = from(pic, 1); r.t1.linear = 0; r.hasT0 = r.hasT1 = 1;
    CHECK(quad(&r, all, kUnit, in, 0, .3f));
    CHECK(whole[(TH / 2) * TW + TW / 2] == 0 && whole[4 * TW + TW / 2] >> 24); // so far a shadow with a hole
    r = onto(out, 80, 4, all);
    r.fs = RV_FS_BRIM_OUTLINE; r.blendOn = 1; r.brimPicture = picture; r.brimGain = 1;
    r.brimIndex = (MalumBrimImage){(uint8_t *)last, NULL, sizeof a, TW * 4, 0, 0, 63, TW, TH};
    r.brimStyle = (MalumBrimStyle){.rim = {0, 0, 0, .3f}, .border = {.2f, .2f, .2f, .2f}, .rim_width = 1, .border_width = 1, .threshold = .5f, .offset = OFF};
    CHECK(quad(&r, all, kUnit, in, 1, 1) == TW * TH);
    for (int y = 6; y < WH - 6; ++y) for (int x = 6; x < WW - 6; ++x) CHECK(whole[(y + OFF) * TW + x + OFF] == app[y * WW + x]); // the genuine contents
}
static void draw(Image s, Rect c, int px, int py) { // everything inside c; pointer at px, py unless px < 0
    const Rect hole = {WX + 6, WY + 6, WX + WW - 6, WY + WH - 6}; // opaque: the wallpaper isn't drawn there
    const Rect strip[4] = {{0, 0, W, hole.y0}, {0, hole.y1, W, H}, {0, hole.y0, hole.x0, hole.y1}, {hole.x1, hole.y0, W, hole.y1}};
    for (int i = 0; i < 4; ++i) {
        RvRaster r = onto(s, 80, 4, c); r.fs = RV_FS_TEX; r.t0 = from((Image){wall, W, H}, 1); r.hasT0 = r.blendOn = 1;
        const float t[4] = {(float)strip[i].x0 / W, (float)strip[i].y0 / H, (float)strip[i].x1 / W, (float)strip[i].y1 / H};
        quad(&r, strip[i], t, t, 1, 1);
    }
    RvRaster r = onto(s, 80, 4, c); r.fs = RV_FS_TEX; r.t0 = from((Image){whole, TW, TH}, 1); r.hasT0 = r.blendOn = 1;
    quad(&r, (Rect){WX - OFF, WY - OFF, WX - OFF + TW, WY - OFF + TH}, kUnit, kUnit, 1, 1);
    if (px < 0) return;
    r = onto(s, 80, 4, c); r.fs = RV_FS_TEX; r.t0 = from((Image){arrow, 12, 16}, 1); r.hasT0 = r.blendOn = 1;
    quad(&r, (Rect){px, py, px + 12, py + 16}, kUnit, kUnit, 1, 1);
}
static void desktop(void) {
    static uint32_t s[2][W * H], want[W * H], bare[W * H];
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) wall[y * W + x] = pattern(x, y);
    for (int y = 0; y < WH; ++y) for (int x = 0; x < WW; ++x) {
        const double qx = fmax(0, fabs(x + .5 - WW / 2.0) - WW / 2.0 + 10), qy = fmax(0, fabs(y + .5 - WH / 2.0) - WH / 2.0 + 10); // a clear margin of 2, as in the captured textures
        const uint32_t a = (uint32_t)(sat(.5 - (hypot(qx, qy) - 8)) * 255 + .5), c = pattern(y * 5, x);
        app[y * WW + x] = a << 24 | ((c >> 16 & 255) * a / 255) << 16 | ((c >> 8 & 255) * a / 255) << 8 | (c & 255) * a / 255;
    }
    for (int i = 0; i < TW * TH; ++i) shade[i] = 0xc0000000u;
    for (int y = 0; y < 16; ++y) for (int x = 0; x < 12; ++x) arrow[y * 12 + x] = x < y ? x ? 0xffffffffu : 0x80404040u : 0;
    window();
    const Rect all = {0, 0, W, H};
    draw((Image){bare, W, H}, all, -1, -1); memcpy(s[0], bare, sizeof bare); memcpy(s[1], bare, sizeof bare);
    int at[2][2] = {{-1, -1}, {-1, -1}};
    for (int frame = 0; frame < 90; ++frame) { // each surface gets back what its own last pointer covered
        const int k = frame & 1, x = 2 + frame * 3 / 2, y = 4 + frame, end = frame >= 88;
        const Image to = {s[k], W, H};
        if (at[k][0] >= 0) draw(to, (Rect){at[k][0], at[k][1], at[k][0] + 12, at[k][1] + 16}, end ? -1 : x, y);
        if (!end) draw(to, (Rect){x, y, x + 12, y + 16}, -1, -1), draw(to, (Rect){x, y, x + 12, y + 16}, x, y);
        at[k][0] = end ? -1 : x; at[k][1] = y;
        memcpy(want, bare, sizeof bare);
        if (!end) draw((Image){want, W, H}, (Rect){x, y, x + 12, y + 16}, x, y);
        CHECK(!memcmp(s[k], want, sizeof want)); // the pointer once, and no trace of an earlier one
    }
    CHECK(!memcmp(s[0], bare, sizeof bare) && !memcmp(s[1], bare, sizeof bare));

    // A copy between surfaces with texture coordinates in pixels, as SkyLight's SimpleTextureFragment draws.
    memset(s[1], 0, sizeof s[1]);
    RvRaster r = onto((Image){s[1], W, H}, 80, 4, all); r.fs = RV_FS_TEX; r.t0 = from((Image){bare, W, H}, 0); r.hasT0 = 1;
    const Rect part = {31, 25, 97, 73}; const float t[4] = {31, 25, 97, 73};
    CHECK(quad(&r, part, t, t, 1, 1) == 66 * 48);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x)
        CHECK(s[1][y * W + x] == (x >= part.x0 && x < part.x1 && y >= part.y0 && y < part.y1 ? bare[y * W + x] : 0));

    // Premultiplied source over destination.
    uint32_t src = 0x80402000u, dst = 0xff808080u;
    r = onto((Image){&dst, 1, 1}, 80, 4, (Rect){0, 0, 1, 1}); r.fs = RV_FS_TEX; r.t0 = from((Image){&src, 1, 1}, 1); r.hasT0 = r.blendOn = 1;
    quad(&r, (Rect){0, 0, 1, 1}, kUnit, kUnit, 1, 1);
    const int o[4] = {255, 0x40 + 64, 0x20 + 64, 64};
    for (int k = 0; k < 4; ++k) CHECK(abs((int)(dst >> (24 - 8 * k) & 255) - o[k]) <= 1);
}

// ---- half-float images
enum { PLAIN, HALF_PIXEL, TWICE, TINT, NO_ALPHA, ADD, ALPHA_ONLY, BYTES, KINDS };
static double in01(_Float16 v) { return signbit(v) ? 0 : v <= 1 ? (double)v : 1; } // not a number: 1, or 0 with a sign
static long images(void) {
    enum { SW = 37, SH = 25, MEM = SH + 5, DW = 50, DH = 40 };
    static _Float16 s[MEM][SW][4], d[DH][DW][4], was[DH][DW][4];
    static uint32_t bytes[MEM * SW]; // rows past the picture must not show
    static const _Float16 odd[] = {-1, (_Float16)-0.0, 2, 1e-7f, (_Float16)INFINITY, (_Float16)-INFINITY, (_Float16)NAN};
    long n = 0;
    for (int round = 0; round < 1600; ++round) {
        const int kind = round % KINDS, over = kind == ADD || rand() % 4, texels = rand() & 1, flip = rand() & 1, wild = rand() % 3 == 0;
        for (int y = 0; y < MEM; ++y) for (int x = 0; x < SW; ++x) {
            const float a = rand() % 3 ? (float)(rand() & 1) : rnd(0, 1); uint32_t word = 0;
            for (int c = 0; c < 4; ++c) {
                const float v = c == 3 ? a : a * rnd(0, 1); const uint32_t b = (uint32_t)(v * 255 + .5f);
                s[y][x][c] = wild && rand() % 9 == 0 ? odd[rand() % 7] : (_Float16)v; word |= b << (c == 3 ? 24 : 16 - 8 * c);
                if (kind == BYTES) s[y][x][c] = (_Float16)((float)b / 255);
            }
            bytes[y * SW + x] = word;
        }
        for (int y = 0; y < DH; ++y) for (int x = 0; x < DW; ++x) for (int c = 0; c < 4; ++c) d[y][x][c] = wild && rand() % 9 == 0 ? odd[rand() % 7] : (_Float16)rnd(0, 1);
        memcpy(was, d, sizeof d);
        // the rectangle at x0, y0 shows the texels from tx, ty; some of them may lie outside the texture
        const int w = 1 + rand() % 30, h = 1 + rand() % 25, x0 = rand() % (DW - w), y0 = rand() % (DH - h), tx = rand() % 16 - 3, ty = rand() % 12 - 3;
        const double step = kind == TWICE ? .5 : 1, shift = kind == HALF_PIXEL ? .5 : 0, tint = kind == TINT ? .5 : 1;
        const Rect clip = {rand() % 20, rand() % 15, DW - rand() % 20, DH - rand() % 15}, at = {x0, y0, x0 + w, y0 + h};
        RvRaster r = onto((Image){(void *)d, DW, DH}, 115, 8, clip);
        r.fs = kind == TINT || rand() & 1 ? RV_FS_TEX : RV_FS_QC; r.qcOp = RV_OP_IMG; r.qcIn0 = RV_IN_SRC; r.blendOn = over; r.hasT0 = 1;
        r.t0 = (RvTex){.base = (uint8_t *)s, .pitch = SW * 8, .len = sizeof s, .w = SW, .h = SH, .pf = 115, .normalized = !texels, .linear = 1, .alphaOnly = kind == ALPHA_ONLY};
        if (kind == BYTES) r.t0.base = (uint8_t *)bytes, r.t0.pitch = SW * 4, r.t0.len = sizeof bytes, r.t0.pf = 80;
        if (kind == NO_ALPHA) r.wmask = 14;
        if (kind == ADD) r.dRGB = r.dA = 1;
        const float iw = texels ? 1 : 1.f / SW, ih = texels ? 1 : 1.f / SH;
        float t[4] = {(float)(tx + shift) * iw, (float)ty * ih, (float)(tx + shift + w * step) * iw, (float)(ty + h * step) * ih};
        if (flip) { const float k = t[1]; t[1] = t[3]; t[3] = k; }
        quad(&r, at, t, t, (float)tint, (float)tint);
        for (int y = 0; y < DH; ++y) for (int x = 0; x < DW; ++x) {
            if (x < at.x0 || x >= at.x1 || y < at.y0 || y >= at.y1 || x < clip.x0 || x >= clip.x1 || y < clip.y0 || y >= clip.y1) { CHECK(!memcmp(d[y][x], was[y][x], 8)); continue; }
            const double u = tx + shift + (x - x0 + .5) * step - .5, v = ty + ((flip ? y0 + h - 1 - y : y - y0) + .5) * step - .5;
            const int ix = (int)floor(u), iy = (int)floor(v); double c4[4] = {0};
            for (int j = 0; j < 2; ++j) for (int i = 0; i < 2; ++i) {
                const _Float16 *q = s[(int)fmin(fmax(iy + j, 0), SH - 1)][(int)fmin(fmax(ix + i, 0), SW - 1)];
                for (int c = 0; c < 4; ++c) c4[c] += (i ? u - ix : 1 - u + ix) * (j ? v - iy : 1 - v + iy) * tint * in01(q[kind == ALPHA_ONLY ? 3 : c]);
            }
            const int inside = u >= 0 && v >= 0 && u < SW && v < SH, row = tx + fmax(0, clip.x0 - x0) >= 0 && tx + fmin(w, clip.x1 - x0) <= SW;
            const int exact = kind == PLAIN && inside && row; // the old way was off by up to .011
            for (int c = 0; c < 4; ++c) {
                const double sum = !over ? c4[c] : c4[c] + in01(was[y][x][c]) * (kind == ADD ? 1 : 1 - c4[3]);
                const double want = kind == NO_ALPHA && c == 3 ? in01(was[y][x][3]) : sat(sum);
                CHECK(fabs(in01(d[y][x][c]) - want) < (exact ? 2.5e-4 : .016));
                CHECK((d[y][x][c] >= 0 && d[y][x][c] <= 1) || !memcmp(&d[y][x][c], &was[y][x][c], 2));
            }
            n += exact;
        }
    }
    CHECK(n > 10000);
    return n;
}

// One colour over half floats: a background, or the fade of a whole screen.
static long colors(void) {
    enum { DW = 150, DH = 30 };
    static _Float16 d[DH][DW][4], was[DH][DW][4];
    static const _Float16 odd[] = {-1, (_Float16)-0.0, 2, 1e-7f, (_Float16)INFINITY, (_Float16)-INFINITY, (_Float16)NAN};
    long n = 0;
    for (int round = 0; round < 800; ++round) {
        enum { USUAL, KEEP_ALPHA, SUM, GRADIENT, CASES };
        const int kind = round % CASES, over = kind == SUM || rand() % 4, wild = rand() % 3 == 0;
        for (int y = 0; y < DH; ++y) for (int x = 0; x < DW; ++x) for (int c = 0; c < 4; ++c) d[y][x][c] = wild && rand() % 9 == 0 ? odd[rand() % 7] : (_Float16)rnd(0, 1);
        memcpy(was, d, sizeof d);
        const int w = 1 + rand() % DW, h = 1 + rand() % DH, x0 = rand() % (DW - w + 1), y0 = rand() % (DH - h + 1);
        const Rect clip = {rand() % 20, rand() % 9, DW - rand() % 20, DH - rand() % 9}, at = {x0, y0, x0 + w, y0 + h};
        RvRaster r = onto((Image){(void *)d, DW, DH}, 115, 8, clip);
        r.fs = RV_FS_COLOR; r.blendOn = over;
        if (kind == KEEP_ALPHA) r.wmask = 14;
        if (kind == SUM) r.dRGB = r.dA = 1;
        const float alpha = rand() % 4 ? rnd(0, 1) : (float)(rand() & 1), rgb[3] = {alpha * rnd(0, 1), alpha * rnd(0, 1), alpha * rnd(0, 1)};
        RvVert v[4];
        for (int i = 0; i < 4; ++i) {
            const float k = kind == GRADIENT && i & 1 ? .5f : 1;
            v[i] = (RvVert){(float)(i & 1 ? at.x1 : at.x0), (float)(i >> 1 ? at.y1 : at.y0), 0, 0, 0, 0, rgb[0] * k, rgb[1] * k, rgb[2] * k, alpha * k};
        }
        rv_raster_tri(&r, &v[0], &v[1], &v[2]); rv_raster_tri(&r, &v[1], &v[2], &v[3]);
        for (int y = 0; y < DH; ++y) for (int x = 0; x < DW; ++x) {
            if (x < at.x0 || x >= at.x1 || y < at.y0 || y >= at.y1 || x < clip.x0 || x >= clip.x1 || y < clip.y0 || y >= clip.y1) { CHECK(!memcmp(d[y][x], was[y][x], 8)); continue; }
            const double k = kind == GRADIENT ? 1 - .5 * (x - x0 + .5) / w : 1, a = (double)alpha * k;
            for (int c = 0; c < 4; ++c) {
                const double src = (double)(c == 3 ? alpha : rgb[c]) * k, under = in01(was[y][x][c]);
                const double want = kind == KEEP_ALPHA && c == 3 ? under : sat(!over ? src : src + under * (kind == SUM ? 1 : 1 - a));
                // rounded to half once if copied; colour, alpha and sum if blended
                CHECK(fabs(in01(d[y][x][c]) - want) < (kind != USUAL ? .016 : over ? 7.5e-4 : 2.5e-4));
                CHECK((d[y][x][c] >= 0 && d[y][x][c] <= 1) || !memcmp(&d[y][x][c], &was[y][x][c], 2));
            }
            n += kind == USUAL;
        }
    }
    CHECK(n > 100000);
    return n;
}

// The shadow around a window: a small picture stretched, times what the window leaves open.
static double soft(int w, int h, _Float16 p[h][w][4], double u, double v) { // filtered alpha, edges repeated
    const int x = (int)floor(u), y = (int)floor(v); double a = 0;
    for (int j = 0; j < 2; ++j) for (int i = 0; i < 2; ++i)
        a += (i ? u - x : 1 - u + x) * (j ? v - y : 1 - v + y) * in01(p[(int)fmin(fmax(y + j, 0), h - 1)][(int)fmin(fmax(x + i, 0), w - 1)][3]);
    return a;
}
static long shadows(void) {
    enum { SW = 23, SH = 17, HW = 90, HH = 60, DW = 130, DH = 80 };
    static _Float16 s[SH][SW][4], hole[HH][HW][4], d[DH][DW][4], was[DH][DW][4]; static uint32_t bytes[HH * HW];
    static const _Float16 odd[] = {-1, 2, 1e-7f, (_Float16)INFINITY, (_Float16)NAN};
    long n = 0;
    for (int round = 0; round < 420; ++round) {
        enum { USUAL, HOLE_BETWEEN, KEEP_ALPHA, SUM, HOLE_BYTES, NEAREST, CASES };
        const int kind = round % CASES, over = kind == SUM || rand() & 1, wild = rand() % 4 == 0, texels = rand() & 1;
        for (int y = 0; y < SH; ++y) for (int x = 0; x < SW; ++x) for (int c = 0; c < 4; ++c) s[y][x][c] = wild && rand() % 9 == 0 ? odd[rand() % 5] : (_Float16)rnd(0, 1);
        for (int y = 0; y < HH; ++y) for (int x = 0; x < HW; ++x) {
            const uint32_t b = rand() % 3 ? (rand() & 1) * 255u : (uint32_t)rand() % 256; bytes[y * HW + x] = b << 24;
            for (int c = 0; c < 4; ++c) hole[y][x][c] = wild && kind != HOLE_BYTES && rand() % 9 == 0 ? odd[rand() % 5] : (_Float16)((float)b / 255);
        }
        for (int y = 0; y < DH; ++y) for (int x = 0; x < DW; ++x) for (int c = 0; c < 4; ++c) d[y][x][c] = (_Float16)rnd(0, 1);
        memcpy(was, d, sizeof d);
        const int w = 70 + rand() % 60, h = 30 + rand() % 50, hx = rand() % 30 - 20, hy = rand() % 30 - 20;
        const Rect clip = {rand() % 20, rand() % 15, DW - rand() % 20, DH - rand() % 15}, at = {0, 0, w, h};
        const double sx = (double)rnd(-1, 4), sy = (double)rnd(-1, 4), kx = (double)rnd(.1f, .3f), ky = (double)rnd(.1f, .3f), shift = kind == HOLE_BETWEEN ? .5 : 0;
        RvRaster r = onto((Image){(void *)d, DW, DH}, 115, 8, clip);
        r.fs = RV_FS_QC; r.qcOp = RV_OP_PNC; r.qcIn0 = r.qcIn1 = RV_IN_SRC; r.blendOn = over; r.hasT0 = r.hasT1 = 1;
        r.t0 = (RvTex){.base = (uint8_t *)s, .pitch = SW * 8, .len = sizeof s, .w = SW, .h = SH, .pf = 115, .normalized = !texels, .linear = kind != NEAREST};
        r.t1 = (RvTex){.base = (uint8_t *)hole, .pitch = HW * 8, .len = sizeof hole, .w = HW, .h = HH, .pf = 115, .normalized = !texels, .linear = kind == HOLE_BETWEEN || rand() & 1};
        if (kind == HOLE_BYTES) r.t1.base = (uint8_t *)bytes, r.t1.pitch = HW * 4, r.t1.len = sizeof bytes, r.t1.pf = 80;
        if (kind == KEEP_ALPHA) r.wmask = 14;
        if (kind == SUM) r.dRGB = r.dA = 1;
        const double iw = texels ? 1 : 1. / SW, ih = texels ? 1 : 1. / SH, jw = texels ? 1 : 1. / HW, jh = texels ? 1 : 1. / HH;
        const float t0[4] = {(float)(sx * iw), (float)(sy * ih), (float)((sx + w * kx) * iw), (float)((sy + h * ky) * ih)};
        const float t1[4] = {(float)((hx + shift) * jw), (float)(hy * jh), (float)((hx + shift + w) * jw), (float)((hy + h) * jh)};
        const float alpha = rnd(.1f, 1), color = alpha * rnd(0, 1);
        quad(&r, at, t0, t1, color, alpha);
        for (int y = 0; y < DH; ++y) for (int x = 0; x < DW; ++x) {
            if (x >= w || y >= h || x < clip.x0 || x >= clip.x1 || y < clip.y0 || y >= clip.y1) { CHECK(!memcmp(d[y][x], was[y][x], 8)); continue; }
            const double u = sx + (x + .5) * kx - .5, v = sy + (y + .5) * ky - .5;
            if (kind == NEAREST && (fabs(u + .5 - rint(u + .5)) < .01 || fabs(v + .5 - rint(v + .5)) < .01)) continue; // either texel
            const double shade = kind == NEAREST ? soft(SW, SH, s, floor(u + .5), floor(v + .5)) : soft(SW, SH, s, u, v);
            const double k = shade * (1 - soft(HW, HH, hole, hx + shift + x, hy + y));
            for (int c = 0; c < 4; ++c) {
                const double src = k * (double)(c == 3 ? alpha : color), under = in01(was[y][x][c]);
                const double want = kind == KEEP_ALPHA && c == 3 ? under : sat(!over ? src : src + under * (kind == SUM ? 1 : 1 - k * (double)alpha));
                // rounded to half once if copied; colour, alpha and sum if blended. A detour through bytes costs up to .01.
                CHECK(fabs((double)d[y][x][c] - want) < (kind != USUAL ? .02 : over ? 7e-4 : 4e-4));
            }
            n += kind == USUAL;
        }
    }
    CHECK(n > 100000);
    return n;
}

// The outline passes drawn by the rasteriser from half floats, against the pixel at a time that brim() checks.
static long outlines(void) {
    enum { PW = 96, PH = 60, IW = 120, IH = 84, DW = 144, DH = 90 };
    static _Float16 p[PH][PW][4], d[DH][DW][4], was[DH][DW][4]; static uint8_t index[2][IH * IW * 8];
    static const _Float16 odd[] = {-1, 2, 1e-7f, (_Float16)INFINITY, (_Float16)NAN, (_Float16)-NAN, (_Float16)-0.0, .5f, (_Float16)(.5f + 0x1p-11f)};
    long exact = 0;
    for (int round = 0; round < 360; ++round) {
        const int off = 1 + rand() % 12, wide = round % 5 == 4, wild = rand() % 3 == 0, between = round % 7 == 6, w = 40 + rand() % 56, h = 25 + rand() % 35;
        const int iw = w + 2 * off, ih = h + 2 * off; const NSUInteger pf = wide ? 103 : 63; const size_t unit = wide ? 8 : 4;
        const float thr = rand() % 4 ? .5f : rand() & 1 ? 0 : -.25f, r = rnd(2, 14);
        for (int y = 0; y < PH; ++y) for (int x = 0; x < PW; ++x) for (int c = 0; c < 4; ++c) p[y][x][c] = 1; // what lies beside the picture must not show
        const int full = rand() % 3 == 0; // up to the texture's borders
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            const double qx = fmax(0, fabs(x + .5 - w / 2.0) - w / 2.0 + 2 + (double)r), qy = fmax(0, fabs(y + .5 - h / 2.0) - h / 2.0 + 2 + (double)r), a = full ? 1 : sat(.5 - (hypot(qx, qy) - (double)r));
            for (int c = 0; c < 4; ++c) p[y][x][c] = wild && rand() % 200 == 0 ? odd[rand() % 9] : (_Float16)(c == 3 ? a : a * (double)rnd(0, 1));
        }
        const MalumBrimImage pic = {(uint8_t *)p, NULL, sizeof p, PW * 8, 0, 0, 115, w, h};
        const float in[4] = {-(float)off / (float)w, -(float)off / (float)h, (float)(iw - off) / (float)w, (float)(ih - off) / (float)h};
        uint8_t *const end[2] = {index[0] + sizeof index[0] - (size_t)(iw * ih) * unit, index[1] + sizeof index[1] - (size_t)(iw * ih) * unit}; // nothing after the second
        const int cut = rand() & 1 ? 9 : 1; const Rect all = {0, 0, iw, ih}, clip = {rand() % cut, rand() % cut, iw - rand() % cut, ih - rand() % cut};
        const float step = between ? .3f / (float)w : 0, moved[4] = {in[0] + step, in[1], in[2] + step, in[3]};
        for (int pass = 0; pass < 4; ++pass) {
            const uint32_t jump = pass == 1 ? (uint32_t)rand() % 40 : 4u >> pass; uint8_t *to = end[pass & 1], *from = end[~pass & 1];
            const MalumBrimImage idx = {from, NULL, (size_t)(iw * ih) * unit, (size_t)iw * unit, 0, 0, pf, iw, ih};
            memset(to, 0, (size_t)(iw * ih) * unit);
            RvRaster k = onto((Image){(void *)to, iw, ih}, pf, unit, clip);
            k.fs = pass ? RV_FS_BRIM_JUMP : RV_FS_BRIM_INIT; k.brimPicture = pic; k.brimIndex = idx; k.brimStyle.threshold = thr; k.brimStyle.offset = (float)off; k.brimJump = jump;
            quad(&k, all, pass ? kUnit : moved, moved, 1, 1);
            for (int y = 0; y < ih; ++y) for (int x = 0; x < iw; ++x) {
                uint32_t want[2] = {0, 0}, got[2]; const float u = ((float)(x - off) + .5f) / (float)w + step, v = ((float)(y - off) + .5f) / (float)h;
                if (x < clip.x0 || x >= clip.x1 || y < clip.y0 || y >= clip.y1) ;
                else if (!pass) malum_brim_init(&pic, thr, u, v, x, y, want);
                else malum_brim_jump(&idx, &pic, u, v, x, y, jump, (uint32_t)off, thr, want);
                malum_brim_index(&(MalumBrimImage){to, NULL, 0, (size_t)iw * unit, 0, 0, pf, iw, ih}, x, y, got);
                CHECK(got[0] == want[0] && got[1] == want[1]);
            }
        }
        for (int y = 0; y < DH; ++y) for (int x = 0; x < DW; ++x) for (int c = 0; c < 4; ++c) d[y][x][c] = (_Float16)rnd(0, 1);
        memcpy(was, d, sizeof d);
        const int kind = round % 6, over = rand() % 4 > 0, mx = rand() % 20 - 4, my = rand() % 12 - 4; // kind 1: gain, 2: alpha kept, 3: added
        const int more = rand() % 3 ? 0 : 12; // beyond the index texture
        const Rect at = {mx - more, my - more, mx + iw + more, my + ih + more}, part = {rand() % 9, rand() % 9, DW - rand() % 9, DH - rand() % 9};
        RvRaster k = onto((Image){(void *)d, DW, DH}, 115, 8, part);
        k.fs = RV_FS_BRIM_OUTLINE; k.brimPicture = pic; k.brimIndex = (MalumBrimImage){end[1], NULL, (size_t)(iw * ih) * unit, (size_t)iw * unit, 0, 0, pf, iw, ih};
        k.brimStyle = (MalumBrimStyle){.rim = {.1f, .1f, .1f, .3f}, .border = {.2f, .1f, .2f, .3f}, .rim_width = 1, .border_width = rnd(.5f, 3), .border_soft = (float)(rand() & 1), .threshold = thr, .offset = (float)off};
        k.brimGain = kind == 1 ? .5f : 1; k.wmask = kind == 2 ? 14 : 15; k.blendOn = over; if (kind == 3) k.dRGB = k.dA = 1;
        for (int i = 0; i < 40 && !wide; ++i) { // rows of any place, also where the index texture ends before the picture
            const int m = 1 + rand() % 40, px = rand() % (iw + 30) - 20, py = rand() % ih, tx = rand() % (w + 30) - 20, ty = rand() % h; _Float16 row[41][4];
            malum_brim_outline_row(&k.brimIndex, &pic, &k.brimStyle, px, py, tx, ty, m, (uint8_t *)row, 0);
            for (int x = 0; x < m; ++x) {
                float c4[4]; malum_brim_outline_at(&k.brimIndex, &pic, &k.brimStyle, (float)(px + x), (float)py, tx + x, ty, 1, c4);
                for (int c = 0; c < 4; ++c) CHECK((double)row[x][c] == in01((_Float16)c4[c]));
            }
        }
        const int fast = !wide && !between && kind != 1 && kind != 2 && !(kind == 3 && over);
        if (wild && !fast) continue; // the way through bytes has no answer to what isn't a number
        const float ex = (float)more / (float)iw, ey = (float)more / (float)ih, px = (float)more / (float)w, py = (float)more / (float)h;
        quad(&k, at, (float[]){-ex, -ey, 1 + ex, 1 + ey}, (float[]){moved[0] - px, moved[1] - py, moved[2] + px, moved[3] + py}, 1, 1);
        for (int y = 0; y < DH; ++y) for (int x = 0; x < DW; ++x) {
            if (x < at.x0 || x >= at.x1 || y < at.y0 || y >= at.y1 || x < part.x0 || x >= part.x1 || y < part.y0 || y >= part.y1) { CHECK(!memcmp(d[y][x], was[y][x], 8)); continue; }
            const int ix = x - mx, iy = y - my; float c4[4];
            malum_brim_outline(&k.brimIndex, &pic, &k.brimStyle, ((float)ix + .5f) / (float)iw, ((float)iy + .5f) / (float)ih, ((float)(ix - off) + .5f) / (float)w + step, ((float)(iy - off) + .5f) / (float)h, k.brimGain, c4);
            for (int c = 0; c < 4; ++c) {
                const double src = in01((_Float16)c4[c]), a = in01((_Float16)c4[3]), under = (double)was[y][x][c];
                const double want = kind == 2 && c == 3 ? under : sat(!over ? src : src + under * (kind == 3 ? 1 : 1 - a));
                CHECK(fabs((double)d[y][x][c] - want) < (fast ? 7e-4 : .02));
            }
            exact += fast;
        }
    }
    CHECK(exact > 100000);
    return exact;
}

int main(void) {
    srand(7);
    const long n = brim();
    corner();
    clears();
    desktop();
    const long m = images(), k = shadows(), o = outlines(), f = colors();
    printf("PASS window steps without a GPU (%ld + %ld outline pixels, %ld blended, %ld of shadow, %ld of one colour)\n", n, o, m, k, f);
    return 0;
}
