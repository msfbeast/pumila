#pragma once
// QuartzCore's "sup" image input (function 11): a corner with Apple's continuous curve, x and y from 0 at the corner's
// inner end to 1 at the straight edges. From supercircle_image in QuartzCore's AIR, macOS 27.2.1. 'blend' is the
// input's first image argument: how much each axis (x: where y is larger, y: elsewhere) uses the tighter curve.

// Distance beyond the shape; negative inside.
static inline float malum_supercircle_field(float x, float y, const float blend[2]) {
    x = __builtin_fabsf(x);
    y = __builtin_fabsf(y);
    const float large = x > y ? x : y, small = x > y ? y : x;
    const float r = large == 0 ? 0 : small / large;
    const float curve = r * r * (((3.15601f - .926054f * r) * r - 3.64122f) * r * r + 1.26803f * r + .268531f);
    const float smooth = __builtin_sqrtf(x * x + y * y) + 1 - 1 / (1 - curve);
    const float a = 1.5286649465560913f * x - .528665f, b = 1.5286649465560913f * y - .528665f;
    const float ax = a > 0 ? a : 0, by = b > 0 ? b : 0;
    const float tight = .6541655659675598f * __builtin_sqrtf(ax * ax + by * by) + .3458344340324402f;
    const float k = y > x ? blend[0] : blend[1];
    return (float)(_Float16)(smooth + (tight - smooth) * k - 1);
}

// Coverage where one pixel is 'dx' by 'dy' of the shape's units.
static inline float malum_supercircle(float x, float y, float dx, float dy, const float blend[2]) {
    const float d = malum_supercircle_field(x, y, blend);
    float width = __builtin_fabsf(malum_supercircle_field(x + dx, y, blend) - d) +
                  __builtin_fabsf(malum_supercircle_field(x, y + dy, blend) - d);
    if (!(width > 1e-4f)) width = 1e-4f;
    const float c = .5f - d / width;
    return !(c > 0) ? 0 : c < 1 ? c : 1;
}

// Signed distance to a rectangle of half extents 'half' whose corners have the radius 'radius' and the continuous curve,
// for a point in the corner's quarter (x, y >= 0 inside it); 'normal' points outwards. supercircle_sdf in the AIR.
static inline float malum_supercircle_distance(float x, float y, const float half[2], float radius, float bx, float by,
                                               float normal[2]) {
    const float r = __builtin_fabsf(radius), wide = 1.5286649465560913f * r, most = bx > by ? bx : by;
    const float inner = wide + (r - wide) * most;
    const float qx = x - half[0], qy = y - half[1], ax = qx + inner, ay = qy + inner;
    const float edge = ax > ay ? ax : ay, px = ax > 0 ? ax : 0, py = ay > 0 ? ay : 0;
    normal[0] = ax > ay;
    normal[1] = !(ax > ay);
    if (px + py > 0) {
        const float inverse = 1 / __builtin_sqrtf(px * px + py * py);
        normal[0] = px * inverse;
        normal[1] = py * inverse;
    }
    if (!(wide > 1e-6f)) return edge;
    float cx = (qx + wide) / wide, cy = (qy + wide) / wide;
    cx = cx > 0 ? cx : 0;
    cy = cy > 0 ? cy : 0;
    const float large = cx > cy ? cx : cy, small = cx > cy ? cy : cx, t = large == 0 ? 0 : small / large;
    const float length = __builtin_sqrtf(cx * cx + cy * cy);
    const float curve = (((3.15601f - .926054f * t) * t - 3.64122f) * t + 1.26803f) * t + .268531f;
    const float smooth = length + 1 - 1 / (1 - t * t * (length < 1 ? length : 1) * curve);
    const float a = 1.5286649465560913f * cx - .528665f, b = 1.5286649465560913f * cy - .528665f;
    const float tx = a > 0 ? a : 0, ty = b > 0 ? b : 0;
    const float tight = .6541655659675598f * __builtin_sqrtf(tx * tx + ty * ty) + .3458344340324402f;
    float side = cy > cx ? t - .5f : 1.5f - t;
    side = side < 0 ? 0 : side > 1 ? 1 : side;
    const float k = bx + (by - bx) * side;
    return (edge < 0 ? edge : 0) + wide * (smooth + (tight - smooth) * k - 1);
}

// The inputs "rsd", "scd" and "usd" (functions 20 to 22): out = distance, normal, 1. arg: half extents, -, how round the
// normals are; the normals' 2 x 2 transform; then for scd the two blends and the radius, for usd the radii of the
// corners (-x, +y), (+x, +y), (+x, -y) and (-x, -y).
enum { MALUM_SHAPE_RECT, MALUM_SHAPE_ROUND, MALUM_SHAPE_CORNERS };
static inline void malum_shape(int kind, const float arg[12], float x, float y, float out[4]) {
    const float ux = __builtin_fabsf(x), uy = __builtin_fabsf(y), sx = x >= 0 ? 1 : -1, sy = y >= 0 ? 1 : -1;
    const float *const corner = arg + 8;
    float d, n[2];
    if (kind == MALUM_SHAPE_ROUND) {
        d = malum_supercircle_distance(ux, uy, arg, corner[2], corner[0], corner[1], n);
        n[0] *= sx;
        n[1] *= sy;
    } else if (kind == MALUM_SHAPE_CORNERS) {
        // the curve of a side whose two corners leave too little room for it gets tighter; top, right, bottom, left
        const float mean[4] = {(corner[0] + corner[1]) * .5f, (corner[0] + corner[3]) * .5f,
                               (corner[3] + corner[2]) * .5f, (corner[1] + corner[2]) * .5f};
        float tight[4];
        for (int k = 0; k < 4; ++k) {
            const float v = (-1.5286649465560913f - arg[k & 1] / mean[k]) * -1.891557216644287f;
            tight[k] = mean[k] < 0 ? (v < 0 ? 0 : v > 1 ? 1 : v) : 1;
        }
        static const signed char kSide[4][2] = {{1, 1}, {-1, 1}, {1, -1}, {-1, -1}};
        static const unsigned char kRadius[4] = {1, 0, 2, 3}, kBlend[4][2] = {{0, 3}, {0, 1}, {2, 3}, {2, 1}};
        d = 0;
        n[0] = n[1] = 0;
        for (int k = 0; k < 4; ++k) {
            float m[2];
            const float e = malum_supercircle_distance(x * kSide[k][0], y * kSide[k][1], arg, corner[kRadius[k]],
                                                       tight[kBlend[k][0]], tight[kBlend[k][1]], m);
            if (k && !(e > d)) continue;
            d = e;
            n[0] = m[0] * kSide[k][0];
            n[1] = m[1] * kSide[k][1];
        }
    } else {
        const float qx = ux - arg[0], qy = uy - arg[1];
        d = qx > qy ? qx : qy;
        n[0] = qx > qy ? sx : 0;
        n[1] = qx > qy ? 0 : sy;
    }
    const float ey = arg[1] != 0 ? arg[0] * y / arg[1] : y, square = x * x + ey * ey;
    const float inverse = square > 0 ? 1 / __builtin_sqrtf(square) : 0;
    float nx = n[0] + (x * inverse - n[0]) * arg[3], ny = n[1] + (ey * inverse - n[1]) * arg[3];
    const float size = nx * nx + ny * ny;
    if (size > 0) {
        nx /= __builtin_sqrtf(size);
        ny /= __builtin_sqrtf(size);
    }
    out[0] = d;
    out[1] = arg[4] * nx + arg[5] * ny;
    out[2] = arg[6] * nx + arg[7] * ny;
    out[3] = 1;
}
