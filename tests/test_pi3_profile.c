/* The profiler's file on a card image, argv[1]: prints how many blocks it found, then writes the whole file through
 * file_write(), each block with its number. Everything else in profile.c needs a Pi. */
#include <stdio.h>
#define PI3_PROFILE 200u
#define PI3_CPUS 4
#include "../malum-xlate/pi3/profile.c"

Pi3Stats pi3_stats;
static FILE *card;
void uart_puts_raw(const char *s) { (void)s; }
void uart_hex_raw(uint64_t v) { (void)v; }
int sd_card_try_lock(void) { return 0; }
void sd_card_unlock(void) {}
int sd_card_write(uint32_t lba, uint32_t *from, uint32_t blocks) {
    return !fseeko(card, (off_t)lba * 512, SEEK_SET) && fwrite(from, 512, blocks, card) == blocks;
}
int sd_card_read(uint32_t lba, uint32_t *to, uint32_t blocks) {
    return !fseeko(card, (off_t)lba * 512, SEEK_SET) && fread(to, 512, blocks, card) == blocks;
}

int main(int argc, char **argv) {
    static uint32_t data[7u * 128u];
    if (argc < 2 || !(card = fopen(argv[1], "r+b"))) return 1;
    file_blocks = profile_find(read_one);
    printf("%u\n", file_blocks);
    for (uint32_t b = 0; b < file_blocks; b += 7u) {
        const uint32_t n = file_blocks - b < 7u ? file_blocks - b : 7u;
        for (uint32_t i = 0; i < n * 128u; ++i) data[i] = 0xab000000u + b + i / 128u;
        if (!file_write(b, data, n)) return 2;
    }
    if (file_write(file_blocks, data, 1) || (file_blocks && file_write(file_blocks - 1u, data, 2))) return 3;
    return fclose(card) != 0;
}
