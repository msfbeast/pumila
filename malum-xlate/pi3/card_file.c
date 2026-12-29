/* SPDX-License-Identifier: MIT */
#include "card_file.h"
#include "sd_disk.h"

#ifdef PI3_PROFILE
static uint32_t le(const uint8_t *p, unsigned bytes) {
    uint32_t v = 0;
    for (unsigned i = bytes; i--;) v = v << 8 | p[i];
    return v;
}

/* A long file's chain has 128 links in each block: read it once for all of them. TO is always the same place. */
static uint32_t have; /* the block that is there; the one at 0 is always read again */
static int read(uint32_t lba, uint32_t *to) {
    if (lba && lba == have) return 1;
    have = 0;
    if (!sd_card_read(lba, to, 1)) return 0;
    have = lba;
    return 1;
}

static int same(const uint8_t *p, const char *text) {
    while (*text)
        if (*p++ != (uint8_t)*text++) return 0;
    return 1;
}

static uint32_t find(CardFile *f, const char *name, const char *begin) {
    static uint32_t words[128] __attribute__((aligned(64))); /* whole cache lines: DMA may fill it */
    const uint8_t *const b = (const uint8_t *)words;
    if (!read(0, words) || b[510] != 0x55u || b[511] != 0xaau || b[446 + 4] != 0x0cu) return 0;
    const uint32_t volume = le(b + 446 + 8, 4);
    if (!read(volume, words) || !same(b + 82, "FAT32   ") || le(b + 11, 2) != 512u || !b[13]) return 0;
    const uint32_t sectors = le(b + 32, 4), per_cluster = b[13], fat = volume + le(b + 14, 2), data = fat + b[16] * le(b + 36, 4);
    uint32_t cluster = le(b + 44, 4), start = 0, size = 0;
#define NEXT(c) (read(fat + (c) / 128u, words) ? words[(c) % 128u] & 0x0fffffffu : 0u)
    for (unsigned guard = 0; !start && guard < 64u && cluster >= 2u && cluster < 0x0ffffff8u; ++guard) {
        for (uint32_t s = 0; s < per_cluster && !start; ++s) {
            if (!read(data + (cluster - 2u) * per_cluster + s, words)) return 0;
            for (unsigned e = 0; e < 512u; e += 32u) {
                if (!b[e]) return 0; /* no more entries */
                if (!same(b + e, name) || (b[e + 11] & 0x18u)) continue;
                start = le(b + e + 20, 2) << 16 | le(b + e + 26, 2);
                size = le(b + e + 28, 4) / 512u;
                break;
            }
        }
        if (!start) cluster = NEXT(cluster);
    }
    if (start < 2u || size < 16u) return 0;
    size -= size % per_cluster;
    const uint32_t clusters = (volume + sectors - data) / per_cluster + 2u;
    f->pieces = 0;
    for (uint32_t i = 0, before = 0; i < size / per_cluster; ++i) {
        if (start < 2u || start >= clusters) return 0;
        if (!i || start != before + 1u) {
            if (f->pieces == CARD_FILE_PIECES) return 0;
            f->piece[f->pieces].block = i * per_cluster;
            f->piece[f->pieces++].lba = data + (start - 2u) * per_cluster;
        }
        before = start;
        start = NEXT(start);
    }
    f->piece[f->pieces].block = size;
    return read(f->piece[0].lba, words) && same(b, begin) ? size : 0u;
#undef NEXT
}

void card_file_find(CardFile *f, const char *name, const char *start) {
    have = 0;
    f->blocks = find(f, name, start);
}

int card_file_write(const CardFile *f, uint32_t block, uint32_t *from, uint32_t blocks) {
    if (block >= f->blocks || blocks > f->blocks - block) return 0;
    for (uint32_t p = 0; p < f->pieces && blocks; ++p) {
        if (block >= f->piece[p + 1u].block) continue;
        const uint32_t room = f->piece[p + 1u].block - block, n = blocks < room ? blocks : room;
        if (!sd_card_write(f->piece[p].lba + (block - f->piece[p].block), from, n)) return 0;
        block += n;
        from += n * 128u;
        blocks -= n;
    }
    return !blocks;
}
#endif
