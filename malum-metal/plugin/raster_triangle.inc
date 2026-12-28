/* CPU rasteriser: one triangle.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* The next two draw most of what WindowServer shows without a GPU, from RGBA16Float to RGBA16Float. */
static int rv_half_target(const RvRaster *R) {
    return R->dstPf == 115u && !R->dstAlpha && R->wmask == 15u && !R->plusD && !R->needDst && !R->blendFn &&
           (!R->blendOn || rv_source_over(R));
}

/* Is each pixel of a row one texel, to the 1/512 below which rv_sample doesn't filter? u, v: the first pixel;
 * x, y: its texel, which may lie outside the texture. */
static int rv_texel_row(const RvTex *t, int n, float u, float v, float dux, float dvx, long *x, long *y) {
    const float w = t->normalized ? (float)t->w : 1.0f, h = t->normalized ? (float)t->h : 1.0f;
    const float last = (float)(n - 1), near = 1.0f / 512.0f;
    const float s = u * w - 0.5f, r = v * h - 0.5f, tx = rv_floorf(s + 0.5f), ty = rv_floorf(r + 0.5f);
    const float off[] = {s - tx, (u + dux * last) * w - 0.5f - (tx + last), r - ty,
                         (v + dvx * last) * h - 0.5f - ty};
    for (int i = 0; i < 4; ++i)
        if (!(off[i] > -near && off[i] < near)) return 0;
    if (!(tx > -1e6f && tx < 1e6f && ty > -1e6f && ty < 1e6f)) return 0;
    *x = (long)tx;
    *y = (long)ty;
    return 1;
}

/* Row y of an RGBA16Float texture, the nearest one if y lies outside; NULL if its memory is too short. */
static const uint8_t *rv_half_row(const RvTex *t, long y) {
    const size_t at = (size_t)(y < 0 ? 0 : y < t->h ? y : t->h - 1) * t->pitch;
    return t->w > 0 && t->h > 0 && at + (size_t)t->w * 8u <= t->len ? t->base + at : NULL;
}

/* A plain image, copied or source-over. */
static int rv_half_image_row(const RvRaster *R, uint8_t *dst, int n, float u, float v, float dux, float dvx) {
    const RvTex *t = &R->t0;
    const int image = R->fs == RV_FS_TEX || (R->fs == RV_FS_QC && R->qcOp == RV_OP_IMG &&
                                             R->qcIn0 == RV_IN_SRC && R->texFn == RV_TF_NONE);
    long x, y;
    if (!image || !R->hasT0 || t->pf != 115u || t->alphaOnly || !rv_half_target(R) ||
        !rv_texel_row(t, n, u, v, dux, dvx, &x, &y) || x < 0 || x + n > t->w)
        return 0;
    const uint8_t *row = rv_half_row(t, y);
    if (!row) return 0;
    malum_blend_half_row(row + (size_t)x * 8u, dst, (size_t)n, R->blendOn);
    return 1;
}

/* One colour, copied or source-over: backgrounds, and the fade of a whole screen. */
static int rv_half_color_row(const RvRaster *R, uint8_t *dst, int n, const float color[4]) {
    if (R->fs != RV_FS_COLOR || !rv_half_target(R)) return 0;
    __fp16 row[64][4];
    const int filled = n < 64 ? n : 64;
    for (int i = 0; i < filled; ++i)
        for (int c = 0; c < 4; ++c)
            row[i][c] = (__fp16)color[c];
    for (int i = 0; i < n; i += 64)
        malum_blend_half_row((const uint8_t *)row, dst + (size_t)i * 8u, (size_t)(n - i < 64 ? n - i : 64), R->blendOn);
    return 1;
}

/* The shadow around a window: colour * t0.a * (1 - t1.a), t0 stretched and t1 one texel per pixel. */
static int rv_half_shadow_row(const RvRaster *R, uint8_t *dst, int n, const RvVert *at, const float color[4],
                              float du0, float dv0, float du1, float dv1) {
    const RvTex *t = &R->t0, *win = &R->t1;
    long x, y;
    if (R->fs != RV_FS_QC || R->qcOp != RV_OP_PNC || R->texFn != RV_TF_NONE || R->qcIn0 != RV_IN_SRC ||
        R->qcIn1 != RV_IN_SRC || !R->hasT0 || !R->hasT1 || t->pf != 115u || win->pf != 115u || !t->linear ||
        !rv_half_target(R) || !rv_texel_row(win, n, at->u1, at->v1, du1, dv1, &x, &y))
        return 0;
    const float w = t->normalized ? (float)t->w : 1.0f, h = t->normalized ? (float)t->h : 1.0f;
    const float tilt = dv0 * h * (float)n, down = at->v0 * h - 0.5f, top = rv_floorf(down);
    if (!(tilt > -1.0f / 512.0f && tilt < 1.0f / 512.0f && top > -1e6f && top < 1e6f)) return 0;
    const uint8_t *hole = rv_half_row(win, y);
    const MalumAlphaRow shade = {{rv_half_row(t, (long)top), rv_half_row(t, (long)top + 1)},
                                 down - top, at->u0 * w - 0.5f, du0 * w, (float)(t->w - 1)};
    if (!hole || !shade.row[0] || !shade.row[1]) return 0;
    uint8_t part[64 * 8];
    for (int i = 0; i < n; i += 64) {
        const size_t m = (size_t)(n - i < 64 ? n - i : 64);
        MalumAlphaRow from = shade;
        from.s += (float)i * from.step;
        malum_shadow_half_row(&from, hole, x + i, win->w, color, R->blendOn ? part : dst + (size_t)i * 8u, m);
        if (R->blendOn) malum_blend_half_row(part, dst + (size_t)i * 8u, m, 1);
    }
    return 1;
}

/* The picture of an outline pass as rv_texel_row takes it. */
static int rv_brim_row(const MalumBrimImage *image, int n, float u, float v, float dux, float dvx, long *x, long *y) {
    const RvTex t = {.w = image->width, .h = image->height, .normalized = 1};
    return rv_texel_row(&t, n, u, v, dux, dvx, x, y);
}

/* Rasterise one triangle (window coordinates) into R->dst. */
static void rv_raster_tri(RvRaster *R, const RvVert *a, const RvVert *b, const RvVert *c) {
    float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
    if (!(area > 1e-6f || area < -1e-6f) || !rv_isfinite(area)) return;
    if (area < 0.0f) {
        const RvVert *t = b;
        b = c;
        c = t;
        area = -area;
    }
    /* Attribute gradients: A(x,y) = A_a + dAdx*(x - a.x) + dAdy*(y - a.y) */
    float e1x = b->x - a->x, e1y = b->y - a->y, e2x = c->x - a->x, e2y = c->y - a->y;
    float inv = 1.0f / area;
#define RV_GRAD(F, DX, DY)                                                                                   \
    float DX = ((b->F - a->F) * e2y - (c->F - a->F) * e1y) * inv;                                            \
    float DY = ((c->F - a->F) * e1x - (b->F - a->F) * e2x) * inv;
    RV_GRAD(u0, du0x, du0y)
    RV_GRAD(v0, dv0x, dv0y)
    RV_GRAD(u1, du1x, du1y)
    RV_GRAD(v1, dv1x, dv1y)
#undef RV_GRAD
    float pu0 = __builtin_sqrtf(du0x * du0x + du0y * du0y), pv0 = __builtin_sqrtf(dv0x * dv0x + dv0y * dv0y);
    float pu1 = __builtin_sqrtf(du1x * du1x + du1y * du1y), pv1 = __builtin_sqrtf(dv1x * dv1x + dv1y * dv1y);
    int constColor = (a->r == b->r && a->r == c->r && a->g == b->g && a->g == c->g && a->b == b->b &&
                      a->b == c->b && a->a == b->a && a->a == c->a);
    float drx = 0, dry = 0, dgx = 0, dgy = 0, dbx = 0, dby = 0, dax = 0, day = 0;
    if (!constColor) {
        drx = ((b->r - a->r) * e2y - (c->r - a->r) * e1y) * inv;
        dry = ((c->r - a->r) * e1x - (b->r - a->r) * e2x) * inv;
        dgx = ((b->g - a->g) * e2y - (c->g - a->g) * e1y) * inv;
        dgy = ((c->g - a->g) * e1x - (b->g - a->g) * e2x) * inv;
        dbx = ((b->b - a->b) * e2y - (c->b - a->b) * e1y) * inv;
        dby = ((c->b - a->b) * e1x - (b->b - a->b) * e2x) * inv;
        dax = ((b->a - a->a) * e2y - (c->a - a->a) * e1y) * inv;
        day = ((c->a - a->a) * e1x - (b->a - a->a) * e2x) * inv;
    }
    uint32_t cmr = rv_q256(a->r), cmg = rv_q256(a->g), cmb = rv_q256(a->b), cma = rv_q256(a->a);
    int whiteColor = constColor && cmr == 256u && cmg == 256u && cmb == 256u && cma == 256u;
    uint32_t solid = rv_color_bgra(a->r, a->g, a->b, a->a);

    float minY = a->y, maxY = a->y;
    if (b->y < minY) minY = b->y;
    if (b->y > maxY) maxY = b->y;
    if (c->y < minY) minY = c->y;
    if (c->y > maxY) maxY = c->y;
    int y0 = (int)rv_ceilf(minY - 0.5f), y1 = (int)rv_floorf(maxY - 0.5f);
    if (y0 < R->clipY0) y0 = R->clipY0;
    if (y1 > R->clipY1 - 1) y1 = R->clipY1 - 1;
    if (y0 > y1) return;

    const RvVert *V[3] = {a, b, c};
    /* Texture mapping that is exactly one texel per pixel, texel-aligned: sample without filtering. */
    int t0Fast = 0;
    if (R->hasT0 && (R->fs == RV_FS_TEX) && !R->t0.alphaOnly) {
        /* one texel per pixel along x and no shear: each span reads one texel row */
        float stepX = R->t0.normalized ? du0x * (float)R->t0.w : du0x;
        float shear = R->t0.normalized ? dv0x * (float)R->t0.h : dv0x;
        if (stepX > 0.999f && stepX < 1.001f && shear > -0.001f && shear < 0.001f) t0Fast = 1;
    }

    for (int py = y0; py <= y1; ++py) {
        float yc = (float)py + 0.5f;
        float xl = -1e30f, xr = 1e30f;
        int lInc = 1, rInc = 0, empty = 0;
        for (int k = 0; k < 3; ++k) {
            const RvVert *p = V[k], *q = V[(k + 1) % 3];
            float dx = q->x - p->x, dy = q->y - p->y;
            /* inside: E = dx*(yc - p.y) - dy*(x - p.x) >= 0 */
            float Ac = -dy, Cc = dx * (yc - p->y) + dy * p->x;
            int topLeft = (dy < 0.0f) || (dy == 0.0f && dx > 0.0f);
            if (Ac == 0.0f) {
                if (Cc < 0.0f || (Cc == 0.0f && !topLeft)) {
                    empty = 1;
                    break;
                }
            } else {
                float t = -Cc / Ac;
                if (Ac > 0.0f) {
                    if (t > xl) {
                        xl = t;
                        lInc = topLeft;
                    }
                } else {
                    if (t < xr) {
                        xr = t;
                        rInc = topLeft;
                    }
                }
            }
        }
        if (empty) continue;
        int px0, px1;
        if (xl < -1e29f)
            px0 = R->clipX0;
        else {
            float f = xl - 0.5f;
            px0 = lInc ? (int)rv_ceilf(f) : (int)rv_floorf(f) + 1;
        }
        if (xr > 1e29f)
            px1 = R->clipX1 - 1;
        else {
            float f = xr - 0.5f;
            px1 = rInc ? (int)rv_floorf(f) : (int)rv_ceilf(f) - 1;
        }
        if (px0 < R->clipX0) px0 = R->clipX0;
        if (px1 > R->clipX1 - 1) px1 = R->clipX1 - 1;
        if (px0 > px1) continue;
        size_t rowOff = (size_t)py * R->dstPitch;
        NSUInteger dbpp = malum_bpp(R->dstPf);
        if (rowOff + (size_t)(px1 + 1) * dbpp > R->dstLen) continue;
        uint8_t *row = R->dst + rowOff;
        int n = px1 - px0 + 1;
        R->pixels += (uint64_t)n;
        float fx = (float)px0 + 0.5f - a->x, fy = yc - a->y;
        float u0 = a->u0 + du0x * fx + du0y * fy, v0 = a->v0 + dv0x * fx + dv0y * fy;
        float u1 = a->u1 + du1x * fx + du1y * fy, v1 = a->v1 + dv1x * fx + dv1y * fy;
        float cr = a->r, cg = a->g, cb = a->b, ca = a->a;
        if (!constColor) {
            cr += drx * fx + dry * fy;
            cg += dgx * fx + dgy * fy;
            cb += dbx * fx + dby * fy;
            ca += dax * fx + day * fy;
        }
        int fastBgra = (R->dstPf == 80u || R->dstPf == 81u) && R->wmask == 15u && !R->plusD && !R->needDst &&
                       !R->blendFn;

        if (R->fs == RV_FS_BRIM_INIT || R->fs == RV_FS_BRIM_JUMP) {
            const float threshold = R->brimStyle.threshold;
            uint8_t *first = row + (size_t)px0 * dbpp;
            long tx, ty;
            if (R->fs == RV_FS_BRIM_INIT && rv_brim_row(&R->brimPicture, n, u0, v0, du0x, dv0x, &tx, &ty)) {
                malum_brim_init_row(&R->brimPicture, threshold, tx, ty, px0, py, n, first, R->dstPf);
                continue;
            }
            if (R->fs == RV_FS_BRIM_JUMP && rv_brim_row(&R->brimPicture, n, u1, v1, du1x, dv1x, &tx, &ty)) {
                malum_brim_jump_row(&R->brimIndex, &R->brimPicture, tx, ty, px0, py, R->brimJump,
                                    (uint32_t)R->brimStyle.offset, threshold, n, first, R->dstPf);
                continue;
            }
            for (int i = 0; i < n; ++i) {
                uint32_t at[2];
                const float u = (float)i * du0x + u0, v = (float)i * dv0x + v0;
                if (R->fs == RV_FS_BRIM_INIT)
                    malum_brim_init(&R->brimPicture, threshold, u, v, px0 + i, py, at);
                else
                    malum_brim_jump(&R->brimIndex, &R->brimPicture, (float)i * du1x + u1, (float)i * dv1x + v1,
                                    px0 + i, py, R->brimJump, (uint32_t)R->brimStyle.offset, threshold, at);
                malum_brim_store(row + (size_t)(px0 + i) * dbpp, R->dstPf, at);
            }
            continue;
        }
        if (R->texFn == RV_TF_CM4 && R->unbounded && R->dstPf == 115u && !R->blendOn &&
            R->blendFn == RV_BF_NONE && !R->plusD) {
            for (int i = 0; i < n; ++i) {
                uint8_t *pixel = row + (size_t)(px0 + i) * 8;
                __fp16 d[4];
                float src[4], out[4];
                memcpy(d, pixel, sizeof(d));
                fragment_input(R, 0, u0 + i * du0x, v0 + i * dv0x, pu0, pv0, d, src);
                transform_rgba(R->hk, src, out);
                for (int c = 0; c < 4; ++c)
                    if (R->wmask & (8u >> c)) d[c] = out[c];
                memcpy(pixel, d, sizeof(d));
            }
            continue;
        }
        if (R->blendFn == RV_BF_ADC && R->unbounded && R->dstPf == 115u && R->texFn == RV_TF_NONE &&
            (R->fs == RV_FS_COLOR ||
             (R->fs == RV_FS_QC && (R->qcOp == RV_OP_IMG || R->qcOp == RV_OP_MUA || R->qcOp == RV_OP_M1A)))) {
            for (int i = 0; i < n; ++i) {
                __fp16 d[4];
                uint8_t *pixel = row + (size_t)(px0 + i) * sizeof(d);
                memcpy(d, pixel, sizeof(d));
                float src[4] = {1, 1, 1, 1};
                float tint[] = {cr + i * drx, cg + i * dgx, cb + i * dbx, ca + i * dax};
                float weight = 1;
                if (R->fs == RV_FS_QC) {
                    fragment_input(R, 0, u0 + i * du0x, v0 + i * dv0x, pu0, pv0, d, src);
                    if (R->qcOp != RV_OP_IMG) {
                        float mask[4];
                        fragment_input(R, 1, u1 + i * du1x, v1 + i * dv1x, pu1, pv1, d, mask);
                        weight = R->qcOp == RV_OP_MUA ? mask[3] : 1 - mask[3];
                    }
                }
                for (int c = 0; c < 4; ++c)
                    src[c] = (__fp16)(src[c] * tint[c]) * weight;
                add_extended(d, src, R->wmask);
                memcpy(pixel, d, sizeof(d));
            }
            continue;
        }
        if (R->sdfPath) {
            /* float SDF path (spec: rv_sdf_image, rv_sample_h4, rv_sdf_union, rv_dkf) */
            float sw = 1.0f, sh = 1.0f;
            if (R->qcIn0 == RV_IN_SRC && R->t0.normalized) {
                sw = (float)R->t0.w;
                sh = (float)R->t0.h;
            }
            /* fwidth of the distance (unit-gradient field): half the L1 texcoord step per pixel */
            float fwS = 0.5f * (__builtin_fabsf(du0x) * sw + __builtin_fabsf(dv0x) * sh +
                                __builtin_fabsf(du0y) * sw + __builtin_fabsf(dv0y) * sh);
            for (int i = 0; i < n; ++i, u0 += du0x, v0 += dv0x) {
                int px = px0 + i;
                float sd[4];
                if (R->texFn == RV_TF_RIM && (R->qcIn0 == RV_IN_REF || R->qcIn0 == RV_IN_SCF)) {
                    /* fwidth by forward differences along the pixel axes */
                    float d = rv_rim_field(R, u0, v0);
                    float dx = rv_rim_field(R, u0 + du0x, v0 + dv0x) - d;
                    float dy = rv_rim_field(R, u0 + du0y, v0 + dv0y) - d;
                    float cov =
                        rv_sdf_rim(d, __builtin_fabsf(dx) + __builtin_fabsf(dy), R->hk[0], R->hk[1] != 0.0f);
                    if (cov <= 0.0f) continue;
                    float fi = (float)i;
                    uint32_t col = constColor ? solid
                                              : rv_color_bgra(cr + drx * fi, cg + dgx * fi, cb + dbx * fi,
                                                              ca + dax * fi);
                    uint32_t k = (uint32_t)(cov * 256.0f + 0.5f);
                    uint32_t src = rv_mod_color(col, k, k, k, k);
                    uint32_t dpx = rv_dst_read(R, row, px, py);
                    uint32_t out = rv_blend(R, src, dpx);
                    if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
                    rv_dst_write(R, row, px, py, out);
                    continue;
                }
                rv_sdf_sample(R, u0, v0, sd);
                if (R->texFn == RV_TF_RIM) {
                    float fw = fwS; /* distance in texcoord units: unit gradient */
                    float cov = rv_sdf_rim(sd[0], fw, R->hk[0], R->hk[1] != 0.0f);
                    if (cov <= 0.0f) continue;
                    float fi = (float)i;
                    uint32_t col = constColor ? solid
                                              : rv_color_bgra(cr + drx * fi, cg + dgx * fi, cb + dbx * fi,
                                                              ca + dax * fi);
                    uint32_t k = (uint32_t)(cov * 256.0f + 0.5f);
                    uint32_t src = rv_mod_color(col, k, k, k, k);
                    uint32_t dpx = rv_dst_read(R, row, px, py);
                    uint32_t out = rv_blend(R, src, dpx);
                    if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
                    rv_dst_write(R, row, px, py, out);
                    continue;
                }
                if (R->texFn == RV_TF_DFF) {
                    /* ShaderUtils::sdf_fill (generic 60, "Tdff"): u0 = hk[0..3], u1 (fill RGBA) = hk[4..7] */
                    float d = sd[0] + R->hk[0];
                    if (d > 1.0f) continue;
                    float fw = fwS < 1e-4f ? 1e-4f : (fwS > 1.0f ? 1.0f : fwS);
                    float cov = rv_satf(sd[3]) * rv_satf(-d / fw + 0.5f);
                    if (cov <= 0.0f) continue;
                    float c4[4] = {R->hk[4] * cov, R->hk[5] * cov, R->hk[6] * cov, R->hk[7] * cov};
                    uint32_t src = rv_pack_premul(c4);
                    uint32_t dpx = rv_dst_read(R, row, px, py);
                    uint32_t out = R->blendFn == RV_BF_VCM   ? rv_vcm_sover(R, src, dpx)
                                   : R->blendFn == RV_BF_ADC ? add_channels(src, dpx)
                                   : R->blendFn == RV_BF_DRK ? rv_blend_drk(src, dpx)
                                                             : rv_blend(R, src, dpx);
                    if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
                    rv_dst_write(R, row, px, py, out);
                    continue;
                }
                if (R->floatOut) {
                    uint16_t *hp = (uint16_t *)(row + (size_t)px * 8u);
                    float o[4] = {sd[0], sd[1], sd[2], sd[3]};
                    if (R->blendFn == RV_BF_SDFU) {
                        float d[4];
                        for (int c = 0; c < 4; ++c)
                            d[c] = rv_half_to_float(hp[c]);
                        rv_sdf_union(sd, d, R->sdfK, o);
                    }
                    for (int c = 0; c < 4; ++c)
                        if (R->wmask & (8u >> c)) hp[c] = rv_float_to_half(o[c]);
                    continue;
                }
                float c4[4];
                if (!rv_dkf(R->hk, sd, fwS, c4)) continue; /* discard_fragment */
                uint32_t src = rv_pack_premul(c4);
                uint32_t dpx = rv_dst_read(R, row, px, py);
                uint32_t out = R->blendFn == RV_BF_VCM ? rv_vcm_sover(R, src, dpx) : rv_blend(R, src, dpx);
                if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
                rv_dst_write(R, row, px, py, out);
            }
            continue;
        }

        if (R->fs == RV_FS_COLOR && constColor && fastBgra) {
            uint32_t *d = (uint32_t *)row + px0;
            if (!R->blendOn || (solid >> 24) == 255u) {
                for (int i = 0; i < n; ++i)
                    d[i] = solid;
            } else {
                for (int i = 0; i < n; ++i)
                    d[i] = rv_blend(R, solid, d[i]);
            }
            continue;
        }
        if (t0Fast && whiteColor && fastBgra && (R->t0.pf == 80u || R->t0.pf == 81u)) {
            float s = R->t0.normalized ? u0 * (float)R->t0.w : u0;
            float t = R->t0.normalized ? v0 * (float)R->t0.h : v0;
            float fs = s - rv_floorf(s), ft = t - rv_floorf(t);
            int aligned = !R->t0.linear || (fs > 0.49f && fs < 0.51f && ft > 0.49f && ft < 0.51f);
            int tsx = (int)rv_floorf(s), tsy = (int)rv_floorf(t);
            if (aligned && tsy >= 0 && tsy < R->t0.h && tsx >= 0 && tsx + n <= R->t0.w &&
                (size_t)tsy * R->t0.pitch + (size_t)(tsx + n) * 4u <= R->t0.len) {
                const uint32_t *srow = (const uint32_t *)(R->t0.base + (size_t)tsy * R->t0.pitch) + tsx;
                uint32_t *d = (uint32_t *)row + px0;
                if (!R->blendOn) {
                    memcpy(d, srow, (size_t)n * 4u);
                } else if (rv_source_over(R)) {
                    for (int i = 0; i < n; ++i) {
                        uint32_t sp = srow[i];
                        if ((sp >> 24) == 255u)
                            d[i] = sp;
                        else if (sp != 0u)
                            d[i] = rv_blend(R, sp, d[i]);
                    }
                } else {
                    for (int i = 0; i < n; ++i)
                        d[i] = rv_blend(R, srow[i], d[i]);
                }
                continue;
            }
        }
        if (whiteColor && rv_half_image_row(R, row + (size_t)px0 * dbpp, n, u0, v0, du0x, dv0x)) continue;
        if (R->fs == RV_FS_BRIM_OUTLINE && R->brimIndex.format == 63 && R->brimPicture.format == 115 &&
            R->brimGain == 1.0f && rv_half_target(R)) {
            long ix, iy, tx, ty;
            if (rv_brim_row(&R->brimIndex, n, u0, v0, du0x, dv0x, &ix, &iy) &&
                rv_brim_row(&R->brimPicture, n, u1, v1, du1x, dv1x, &tx, &ty)) {
                malum_brim_outline_row(&R->brimIndex, &R->brimPicture, &R->brimStyle, ix, iy, tx, ty, n,
                                       row + (size_t)px0 * dbpp, R->blendOn);
                continue;
            }
        }
        if (constColor) {
            const RvVert first = {.u0 = u0, .v0 = v0, .u1 = u1, .v1 = v1};
            const float color[4] = {rv_satf(a->r), rv_satf(a->g), rv_satf(a->b), rv_satf(a->a)};
            if (rv_half_color_row(R, row + (size_t)px0 * dbpp, n, color)) continue;
            if (rv_half_shadow_row(R, row + (size_t)px0 * dbpp, n, &first, color, du0x, dv0x, du1x, dv1x)) continue;
        }
        const float uStart = u0, vStart = v0, sStart = u1, tStart = v1;
        for (int i = 0; i < n; ++i) {
            int px = px0 + i;
            uint32_t mr, mg, mb, ma;
            if (constColor) {
                mr = cmr;
                mg = cmg;
                mb = cmb;
                ma = cma;
            } else {
                mr = rv_q256(cr);
                mg = rv_q256(cg);
                mb = rv_q256(cb);
                ma = rv_q256(ca);
            }
            uint32_t src;
            uint32_t dpx =
                (R->blendOn || R->wmask != 15u || R->plusD || R->needDst) ? rv_dst_read(R, row, px, py) : 0u;
            switch (R->fs) {
            case RV_FS_COLOR:
                src = constColor ? solid : rv_color_bgra(cr, cg, cb, ca);
                break;
            case RV_FS_TEX:
            case RV_FS_TEX_ALPHA:
                src = R->hasT0 ? rv_sample(&R->t0, u0, v0) : 0xffffffffu;
                if (!(mr == 256u && mg == 256u && mb == 256u && ma == 256u))
                    src = rv_mod_color(src, mr, mg, mb, ma);
                break;
            case RV_FS_TEX_MASK: {
                src = R->hasT0 ? rv_sample(&R->t0, u0, v0) : 0xffffffffu;
                uint32_t m = R->hasT1 ? (rv_sample(&R->t1, u1, v1) >> 24) : 255u;
                uint32_t mm = m + (m >> 7); /* 0..256 */
                src = rv_mod_color(src, (mr * mm) >> 8, (mg * mm) >> 8, (mb * mm) >> 8, (ma * mm) >> 8);
                break;
            }
            case RV_FS_QC: {
                if (R->texFn == RV_TF_CMA) {
                    /* UberShader "cma": (rgb * a, a) of the vertex colour */
                    src = rv_mod_color(0xffffffffu, (mr * ma) >> 8, (mg * ma) >> 8, (mb * ma) >> 8, ma);
                    break;
                }
                src = rv_qc_input(R, R->qcIn0, &R->t0, R->hasT0, u0, v0, pu0, pv0, 0, dpx);
                if (R->texFn == RV_TF_SPL || R->texFn == RV_TF_S1A) {
                    /* UberShader tfn=11 ("spl") / 12: vertex colour * in0.a (or 1 - in0.a) */
                    uint32_t a0 = src >> 24;
                    if (R->texFn == RV_TF_S1A) a0 = 255u - a0;
                    uint32_t k = a0 + (a0 >> 7);
                    src =
                        rv_mod_color(0xffffffffu, (mr * k) >> 8, (mg * k) >> 8, (mb * k) >> 8, (ma * k) >> 8);
                    break;
                }
                if (R->qcOp == RV_OP_LRP || R->qcOp == RV_OP_ADD) {
                    uint32_t s1 = rv_qc_input(R, R->qcIn1, &R->t1, R->hasT1, u1, v1, pu1, pv1, 1, dpx);
                    uint32_t o = 0u;
                    if (R->qcOp == RV_OP_LRP) {
                        /* UberShader tfn=7 ("lrp"): mix(in1, in0, colour.a) */
                        uint32_t w = ma > 256u ? 256u : ma, iw = 256u - w;
                        for (int sh = 0; sh < 32; sh += 8) {
                            uint32_t x = ((((s1 >> sh) & 255u) * iw + ((src >> sh) & 255u) * w + 128u) >> 8);
                            o |= (x > 255u ? 255u : x) << sh;
                        }
                    } else {
                        for (int sh = 0; sh < 32; sh += 8) {
                            uint32_t x = ((s1 >> sh) & 255u) + ((src >> sh) & 255u);
                            o |= (x > 255u ? 255u : x) << sh;
                        }
                    }
                    src = o;
                } else if (R->qcOp == RV_OP_PNC || R->qcOp == RV_OP_BDS || R->qcOp == RV_OP_BVC) {
                    uint32_t s1 = rv_qc_input(R, R->qcIn1, &R->t1, R->hasT1, u1, v1, pu1, pv1, 1, dpx);
                    uint32_t a0 = src >> 24;
                    if (R->qcOp == RV_OP_PNC) {
                        /* colour * in0.a * (1 - in1.a) */
                        uint32_t k = (a0 * (255u - (s1 >> 24)) + 127u) / 255u, kk = k + (k >> 7);
                        src = rv_mod_color(0xffffffffu, (mr * kk) >> 8, (mg * kk) >> 8, (mb * kk) >> 8,
                                           (ma * kk) >> 8);
                    } else if (R->qcOp == RV_OP_BDS) {
                        /* mix(in1, dest, in0.a) */
                        uint32_t o = 0u;
                        for (int sh = 0; sh < 32; sh += 8) {
                            uint32_t x =
                                (((s1 >> sh) & 255u) * (255u - a0) + ((dpx >> sh) & 255u) * a0 + 127u) / 255u;
                            o |= x << sh;
                        }
                        src = o;
                    } else {
                        /* vibrant_color_matrix(in0, in1): recolour in1, weighted by in0.a * colour.a */
                        uint32_t w = (a0 * (ma > 256u ? 256u : ma)) >> 8;
                        src =
                            R->vcmValid ? rv_vcm(R, s1, w + (w >> 7)) : rv_mod_color(s1, 51u, 51u, 51u, 51u);
                    }
                } else if (R->qcOp == RV_OP_MUA || R->qcOp == RV_OP_M1A) {
                    uint32_t m = rv_qc_input(R, R->qcIn1, &R->t1, R->hasT1, u1, v1, pu1, pv1, 1, dpx) >> 24;
                    if (R->qcOp == RV_OP_M1A) m = 255u - m;
                    uint32_t mm = m + (m >> 7);
                    src = rv_mod_color(src, (mr * mm) >> 8, (mg * mm) >> 8, (mb * mm) >> 8, (ma * mm) >> 8);
                } else if (R->qcOp == RV_OP_VCM) {
                    /* UberShader vibrant_color_matrix(image, dest): the matrix recolours the destination
                         * (backdrop), weighted by the stage alpha; no usable matrix: faint source instead */
                    if (R->vcmValid) {
                        uint32_t sa = ((src >> 24) * (ma > 256u ? 256u : ma)) >> 8;
                        src = rv_vcm(R, dpx, sa + (sa >> 7));
                    } else
                        src = rv_mod_color(src, 51u, 51u, 51u, 51u);
                } else if (R->texFn) {
                    /* second operand of mpc: the stage-1 image; with a single image the IR
                         * passes the (absent) stage-1 result, i.e. 0 - so mpc fades in0 per component */
                    uint32_t other =
                        (R->texFn == RV_TF_MIX && R->qcIn1 != RV_IN_NONE)
                            ? rv_qc_input(R, R->qcIn1, &R->t1, R->hasT1, u1, v1, pu1, pv1, 1, dpx)
                            : 0u;
                    src = rv_texfn(R, src, ma, other);
                } else if (!(mr == 256u && mg == 256u && mb == 256u && ma == 256u)) {
                    src = rv_mod_color(src, mr, mg, mb, ma);
                }
                break;
            }
            case RV_FS_SHADOW_ALPHA:
                src = R->hasT0 ? (rv_sample(&R->t0, u0, v0) & 0xff000000u) : 0xff000000u;
                break;
            case RV_FS_VBLUR:
                src = rv_vblur_pixel(R, u0, v0, u1, v1);
                break;
            case RV_FS_BLUR:
                src = rv_blur_pixel(R, u0, v0);
                break;
            case RV_FS_BRIM_OUTLINE: {
                const float f = (float)i;
                float c[4];
                malum_brim_outline(&R->brimIndex, &R->brimPicture, &R->brimStyle, f * du0x + uStart, f * dv0x + vStart,
                                   f * du1x + sStart, f * dv1x + tStart, R->brimGain, c);
                src = rv_pack_premul(c);
                break;
            }
            case RV_FS_GLASS: {
                if (R->glass) {
                    const float dx[2] = {du0x, dv0x}, dy[2] = {du0y, dv0y};
                    float c[4];
                    src = malum_glass_panel(R->glass, u0, v0, dx, dy, u1, v1, c) ? rv_pack_premul(c) : 0;
                    break;
                }
                /* frosted platter: light tint inside the rounded rect, brighter 1px rim */
                float cov = 1.0f, rim = 0.0f;
                if (R->glassOk) {
                    float ax = u0 < 0 ? -u0 : u0, ay = v0 < 0 ? -v0 : v0;
                    float qx = ax - (R->glassHx - R->glassR), qy = ay - (R->glassHy - R->glassR);
                    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
                    float in = qx > qy ? qx : qy;
                    if (in > 0) in = 0;
                    float d = __builtin_sqrtf(ox * ox + oy * oy) + in - R->glassR;
                    float aa = pu0 > pv0 ? pu0 : pv0;
                    if (aa < 1e-3f) aa = 1e-3f;
                    cov = 0.5f - d / aa;
                    cov = cov < 0 ? 0 : (cov > 1 ? 1 : cov);
                    float e = (d / aa + 1.0f);
                    e = e < 0 ? -e : e;
                    rim = 1.0f - e;
                    rim = rim < 0 ? 0 : rim;
                }
                float a = (0.16f + 0.30f * rim) * cov;
                uint32_t q = (uint32_t)(a * 255.0f + 0.5f);
                src = q | (q << 8) | (q << 16) | (q << 24);
                break;
            }
            case RV_FS_GLASS_TEX: {
                if (R->glass) {
                    float c[4];
                    src = rv_glass_textured(R, u0, v0, u1, v1, du1x, dv1x, du1y, dv1y, c) ? rv_pack_premul(c) : 0;
                    break;
                }
                /* Texture-backed Liquid Glass (glass_background_* with variable_blur_vert_lph):
                     * t1 = RGBA16F SDF texture (.r = signed distance, .a = mask), t0 = blurred backdrop.
                     * Applies GlassBackgroundUniforms face_cm0..2 (@80..103), face_opacity (@182), and
                     * optional GlassBackgroundUniformsExt max_luma_complement (@16) per AIR IR. */
                float sd[4] = {100.0f, 0.0f, 0.0f, 0.0f};
                if (R->hasT1) {
                    if (R->t1.pf == 115u || R->t1.pf == 113u || R->t1.pf == 114u)
                        rv_sample_h4(&R->t1, u1, v1, sd);
                    else {
                        uint32_t p = rv_sample(&R->t1, u1, v1);
                        sd[0] = (float)((p >> 16) & 255u) * (1.0f / 255.0f);
                        sd[3] = (float)(p >> 24) * (1.0f / 255.0f);
                    }
                }
                float sx = pu1 * (float)R->t1.w, sy = pv1 * (float)R->t1.h;
                float aa = sx > sy ? sx : sy;
                if (aa < 0.5f) aa = 0.5f;
                float cov = rv_satf(0.5f - sd[0] / aa) * rv_satf(sd[3]);
                if (cov <= 0.0f) {
                    src = 0u;
                    break;
                }
                float e = sd[0] / aa + 1.0f;
                if (e < 0.0f) e = -e;
                float rim = rv_satf(1.0f - e);
                if (R->hasT0 && R->t0.w > 0 && R->t0.h > 0) {
                    float du = 1.5f / (float)R->t0.w, dv = 1.5f / (float)R->t0.h;
                    uint32_t c0 = rv_sample(&R->t0, u0, v0);
                    uint32_t c1 = rv_sample(&R->t0, u0 - du, v0 - dv);
                    uint32_t c2 = rv_sample(&R->t0, u0 + du, v0 - dv);
                    uint32_t c3 = rv_sample(&R->t0, u0 - du, v0 + dv);
                    uint32_t c4 = rv_sample(&R->t0, u0 + du, v0 + dv);
                    float r =
                        (0.4f * ((c0 >> 16) & 255u) + 0.15f * (((c1 >> 16) & 255u) + ((c2 >> 16) & 255u) +
                                                               ((c3 >> 16) & 255u) + ((c4 >> 16) & 255u))) *
                        (1.0f / 255.0f);
                    float g =
                        (0.4f * ((c0 >> 8) & 255u) + 0.15f * (((c1 >> 8) & 255u) + ((c2 >> 8) & 255u) +
                                                              ((c3 >> 8) & 255u) + ((c4 >> 8) & 255u))) *
                        (1.0f / 255.0f);
                    float b = (0.4f * (c0 & 255u) +
                               0.15f * ((c1 & 255u) + (c2 & 255u) + (c3 & 255u) + (c4 & 255u))) *
                              (1.0f / 255.0f);
                    float a0 =
                        (0.4f * (c0 >> 24) + 0.15f * ((c1 >> 24) + (c2 >> 24) + (c3 >> 24) + (c4 >> 24))) *
                        (1.0f / 255.0f);
                    if (a0 > 1e-4f && a0 < 0.999f) {
                        float inv = 1.0f / a0;
                        r *= inv;
                        g *= inv;
                        b *= inv;
                    }
                    if (R->glassCmOk) {
                        float cr = r, cg = g, cb = b;
                        if (R->glassMlc > 0.0f) {
                            float luma = 0.212646f * r + 0.715332f * g + 0.0722046f * b;
                            float s = rv_satf(1.0f - luma * R->glassMlc);
                            float k = 1.0f + 0.300049f * (1.0f - s);
                            float sl = s * luma;
                            cr = sl + (s * r - sl) * k;
                            cg = sl + (s * g - sl) * k;
                            cb = sl + (s * b - sl) * k;
                        }
                        if (R->glassOp > 0.0f) {
                            const float *cm = R->glassCm;
                            float mr = cm[0] * cr + cm[1] * cg + cm[2] * cb + cm[3];
                            float mg = cm[4] * cr + cm[5] * cg + cm[6] * cb + cm[7];
                            float mb = cm[8] * cr + cm[9] * cg + cm[10] * cb + cm[11];
                            r += (mr - r) * R->glassOp;
                            g += (mg - g) * R->glassOp;
                            b += (mb - b) * R->glassOp;
                        }
                        float rimLift = 0.22f * rim;
                        float out[4] = {rv_satf(r + (1.0f - r) * rimLift) * cov,
                                        rv_satf(g + (1.0f - g) * rimLift) * cov,
                                        rv_satf(b + (1.0f - b) * rimLift) * cov, cov};
                        src = rv_pack_premul(out);
                    } else {
                        float frost = 0.12f + 0.25f * rim;
                        float out[4] = {(r + (1.0f - r) * frost) * cov, (g + (1.0f - g) * frost) * cov,
                                        (b + (1.0f - b) * frost) * cov, cov};
                        src = rv_pack_premul(out);
                    }
                } else if (R->glassCmOk && R->glassOp > 0.0f) {
                    float r = rv_satf(R->glassCm[3]), g = rv_satf(R->glassCm[7]), b = rv_satf(R->glassCm[11]);
                    float rimLift = 0.25f * rim;
                    float a = cov * (R->glassOp > 0.35f ? R->glassOp : 0.35f);
                    float out[4] = {rv_satf(r + (1.0f - r) * rimLift) * a,
                                    rv_satf(g + (1.0f - g) * rimLift) * a,
                                    rv_satf(b + (1.0f - b) * rimLift) * a, a};
                    src = rv_pack_premul(out);
                } else {
                    float a = (0.16f + 0.30f * rim) * cov;
                    uint32_t q = (uint32_t)(a * 255.0f + 0.5f);
                    src = q | (q << 8) | (q << 16) | (q << 24);
                }
                break;
            }
            default:
                src = 0u;
                break;
            }
            uint32_t out = R->blendFn == RV_BF_VCM   ? rv_vcm_sover(R, src, dpx)
                           : R->blendFn == RV_BF_CDG ? rv_blend_cdg(src, dpx)
                           : R->blendFn == RV_BF_DRK ? rv_blend_drk(src, dpx)
                           : R->blendFn == RV_BF_ADC ? add_channels(src, dpx)
                           : R->blendFn == RV_BF_COL ? malum_color_blend(src, dpx)
                           : R->plusD                ? rv_blend_plusd(src, dpx)
                                                     : rv_blend(R, src, dpx);
            if (R->wmask != 15u) out = rv_apply_wmask(R->wmask, out, dpx);
            rv_dst_write(R, row, px, py, out);
            u0 += du0x;
            v0 += dv0x;
            u1 += du1x;
            v1 += dv1x;
            if (!constColor) {
                cr += drx;
                cg += dgx;
                cb += dbx;
                ca += dax;
            }
        }
    }
}
