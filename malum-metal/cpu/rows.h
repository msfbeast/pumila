#pragma once
// The blit encoder's copies on the CPU, for a machine without a V3D: rows of bytes from one buffer to another.
#include <stddef.h>
#include <stdint.h>

// 1: 'rows' rows of 'bytes' bytes, 'pitch' apart from 'off' on, lie within 'length' bytes.
static inline int malum_rows_fit(size_t length, size_t off, size_t pitch, size_t bytes, size_t rows) {
    size_t skip, need;
    return rows && !__builtin_mul_overflow(rows - 1, pitch, &skip) && !__builtin_add_overflow(skip, bytes, &need) &&
           off <= length && need <= length - off;
}

// 0: nothing was written.
static inline int malum_cpu_copy_rows(uint8_t *dst, size_t dLength, size_t dOff, size_t dPitch, const uint8_t *src,
                                  size_t sLength, size_t sOff, size_t sPitch, size_t bytes, size_t rows) {
    if (!dst || !src || !malum_rows_fit(dLength, dOff, dPitch, bytes, rows) ||
        !malum_rows_fit(sLength, sOff, sPitch, bytes, rows))
        return 0;
    for (size_t r = 0; r < rows; ++r) __builtin_memmove(dst + dOff + r * dPitch, src + sOff + r * sPitch, bytes);
    return 1;
}
