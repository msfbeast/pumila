#include "cpu/rows.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    srand(1);
    int copied = 0, refused = 0;
    for (int round = 0; round < 20000; ++round) {
        const size_t dl = 1 + rand() % 300, sl = 1 + rand() % 300;
        const size_t bytes = 1 + rand() % 40, rows = 1 + rand() % 9, dp = bytes + rand() % 20, sp = bytes + rand() % 20;
        const size_t doff = rand() % 60, soff = rand() % 60;
        uint8_t *d = malloc(dl), *s = malloc(sl), *want = malloc(dl); // exact sizes: ASan sees any byte outside
        for (size_t i = 0; i < sl; ++i) s[i] = (uint8_t)rand();
        for (size_t i = 0; i < dl; ++i) want[i] = d[i] = (uint8_t)rand();
        const int fits = doff + (rows - 1) * dp + bytes <= dl && soff + (rows - 1) * sp + bytes <= sl;
        if (fits)
            for (size_t r = 0; r < rows; ++r)
                for (size_t x = 0; x < bytes; ++x) want[doff + r * dp + x] = s[soff + r * sp + x];
        assert(malum_cpu_copy_rows(d, dl, doff, dp, s, sl, soff, sp, bytes, rows) == fits);
        assert(!memcmp(d, want, dl));
        fits ? ++copied : ++refused;
        free(d), free(s), free(want);
    }
    uint8_t b[4] = {1, 2, 3, 4};
    assert(!malum_cpu_copy_rows(NULL, 4, 0, 0, b, 4, 0, 0, 1, 1) && !malum_cpu_copy_rows(b, 4, 0, 0, NULL, 4, 0, 0, 1, 1));
    assert(!malum_cpu_copy_rows(b, 4, 0, SIZE_MAX, b, 4, 0, SIZE_MAX, 1, 3)); // no wrap-around
    assert(!malum_cpu_copy_rows(b, 4, SIZE_MAX, 0, b, 4, 0, 0, 1, 1));
    assert(malum_cpu_copy_rows(b, 4, 1, 0, b, 4, 0, 0, 3, 1) && b[1] == 1 && b[2] == 2 && b[3] == 3); // buffer to buffer
    assert(copied > 1000 && refused > 1000);
    printf("copied %d, refused %d\n", copied, refused);
}
