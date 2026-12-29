/* The profiler's file on a card image, argv[1]: prints how many blocks it found, then writes the whole file through
 * card_file_write(), each block with its number. With "log" as argv[2] it runs card_log.c instead, against a kernel's
 * message buffer and panic report made here. The rest of profile.c needs a Pi. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../malum-xlate/pi3/pi3_layout.h"
#undef PI3_PANIC_PA
static char panic_memory[1 << 20] __attribute__((aligned(64)));
#define PI3_PANIC_PA ((uint64_t)panic_memory)
#define PI3_MSGBUF 0x1000ULL
#define PI3_PROFILE 200u
#define PI3_CPUS 4
#include "../malum-xlate/pi3/bcm2837_hw.h"
static uint64_t fake_now;
#define bcm_ticks() fake_now
#define bcm_ticks_in_ms(ms) ((uint64_t)(ms) * 1000u)
#include "../malum-xlate/pi3/card_file.c"
#include "../malum-xlate/pi3/card_log.c"
#include "../malum-xlate/pi3/profile.h"

Pi3Stats pi3_stats;
static FILE *card;
static int locked;
void uart_puts_raw(const char *s) { while (*s) card_log_putc(*s++); }
void uart_hex_raw(uint64_t v) { (void)v; }
int sd_card_try_lock(void) { return !locked; }
void sd_card_unlock(void) {}
int sd_card_write(uint32_t lba, uint32_t *from, uint32_t blocks) {
    return !fseeko(card, (off_t)lba * 512, SEEK_SET) && fwrite(from, 512, blocks, card) == blocks;
}
static unsigned reads;
int sd_card_read(uint32_t lba, uint32_t *to, uint32_t blocks) {
    ++reads;
    if ((uint64_t)to & 63u) return 0; /* DMA could not fill it */
    return !fseeko(card, (off_t)lba * 512, SEEK_SET) && fread(to, 512, blocks, card) == blocks;
}


/* The guest: a message buffer at PI3_MSGBUF, whose text is at 0x100000. */
#define SIZE 4096u
static struct { uint32_t magic, size, next, read; uint64_t text; } guest = {MSGBUF_MAGIC, SIZE, 0, 0, 0x100000};
static char guest_text[SIZE];
static int unmapped, nonsense;
uint64_t profile_guest_pa(uint64_t va) {
    if (unmapped == 1) return 0;
    if (unmapped == 2 && va - guest.text < SIZE / 2u) return 0; /* only the first half of the text */
    if (va - PI3_MSGBUF < sizeof guest) return (uint64_t)&guest + va - PI3_MSGBUF;
    if (va - guest.text < SIZE) return (uint64_t)guest_text + va - guest.text;
    static uint32_t value[9][2] = {{0}, {26432}, {1536}, {16640}, {15680}, {81788928}, {1024}, {40}, {1048576}};
    static const uint64_t at[9] = {VM_INTERNAL, VM_EXTERNAL, VM_FREE, VM_WIRED, VM_SQUEEZED, VM_COMPRESSOR, VM_SWAP_ALL, VM_SWAP_USED, VM_SWAP_UNIT};
    value[0][0] = nonsense ? 1u << 30 : 10560u;
    for (unsigned i = 0; i < 9u; ++i)
        if (va == at[i] || (va == at[i] + 4u && (at[i] & 7u) == 0 && (i == 5 || i == 8))) return (uint64_t)&value[i][va != at[i]];
    abort();
}
uint64_t profile_par(void) { return 0; }
void profile_set_par(uint64_t par) { (void)par; }
const char *profile_process(unsigned cpu) { return cpu ? "" : "launchd"; }
int bcm_property_live(uint32_t tag, uint32_t value, uint32_t out[2]) {
    (void)value;
    out[0] = tag == 0x00030046u ? 0x50001u : 0u;
    out[1] = tag == 0x00030006u ? 61234u : 1200000000u;
    return 1;
}
static void kernel_says(const char *s) {
    for (; *s; ++s, guest.next = (guest.next + 1u) % SIZE) guest_text[guest.next] = *s;
}
static void ticks(unsigned tenths) {
    while (tenths--) card_log_tick(fake_now += 100000u);
}

static int log_test(void) {
    char line[64];
    card_log_init();
    if (!card_log_on()) return puts("off"), 0;
    puts("on");
    kernel_says("first line\nhalf ");
    ticks(1);
    uart_puts_raw("[EL2] hello\r\n");
    kernel_says("a line\n");
    ticks(12);
    for (unsigned i = 0; i < 400; ++i) { /* several times round the kernel's buffer, and over many blocks */
        snprintf(line, sizeof line, "message number %u of many\n", i);
        kernel_says(line);
        unmapped = i % 7u == 3u ? 1 : i % 11u < 3u ? 2 : 0; /* now and then its memory is not there; nothing may be lost */
        locked = i % 5u == 2u;
        ticks(1);
    }
    unmapped = locked = 0;
    ticks(12);
    nonsense = 1;
    ticks(101);
    nonsense = 0;
    ticks(101);
    memcpy(panic_memory, "XNUISHERE", 10); /* it starts: no report yet */
    ticks(40);
    memcpy(panic_memory, "KNUF\1\2panic(cpu 0): \"a test\"\nBacktrace\0\0\0ab\0", 48);
    ticks(40);
    kernel_says("last words\n");
    ticks(1);
    uart_puts_raw("Stopped.\n");
    card_log_finish();
    return 0;
}

static int full_test(void) { /* far more than the file holds */
    card_log_init();
    for (unsigned i = 0; i < 9000; ++i) {
        uart_puts_raw("a line that fills the file\n");
        if (i % 50u == 0) ticks(10);
    }
    printf("%d\n", card_log_on());
    return 0;
}

int main(int argc, char **argv) {
    static uint32_t data[7u * 128u];
    if (argc < 2 || !(card = fopen(argv[1], "r+b"))) return 1;
    if (argc > 2) return (argv[2][0] == 'l' ? log_test() : full_test()) || fclose(card) != 0;
    card_file_find(&file, "PROFILE BIN", PROFILE_MAGIC);
    printf("%u\n", file.blocks);
    if (reads > 20u) return 4; /* not one for every cluster */
    for (uint32_t b = 0; b < file.blocks; b += 7u) {
        const uint32_t n = file.blocks - b < 7u ? file.blocks - b : 7u;
        for (uint32_t i = 0; i < n * 128u; ++i) data[i] = 0xab000000u + b + i / 128u;
        if (!card_file_write(&file, b, data, n)) return 2;
    }
    if (card_file_write(&file, file.blocks, data, 1) || (file.blocks && card_file_write(&file, file.blocks - 1u, data, 2))) return 3;
    return fclose(card) != 0;
}
