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
