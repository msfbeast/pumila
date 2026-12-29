/* sd_disk_call() refuses requests outside the disk or macOS's memory before it touches the card. There is no card here: a request that
 * gets through reads a register that does not exist on this machine, and the program crashes. */
#include <stdio.h>
#include <stdlib.h>
#define PI3_DISK_CALLS
#include "../malum-xlate/pi3/sd_disk.c"

void uart_puts_raw(const char *s) { (void)s; }
void uart_hex_raw(uint64_t v) { (void)v; }
uint32_t bcm_clock_rate(uint32_t c) { (void)c; return 0; }
void bcm_screen_alert(void) {}

static void refused(uint64_t id, uint64_t lba, uint64_t pa, uint64_t count) {
    uint64_t x[4] = {id, lba, pa, count};
    if (!sd_disk_call(id, x) || x[0] != UINT64_MAX) {
        printf("not refused: %llx %llx %llx %llx\n", id, lba, pa, count);
        exit(1);
    }
}

int main(int argc, char **argv) {
    uint64_t x[4] = {0};
    if (argc > 1) { /* one good request: must reach the card */
        x[1] = 0; x[2] = PI3_PHYS_BASE; x[3] = 1;
        sd_disk_call(argv[1][0] == 's' ? PI3_CALL_DISK_START : PI3_CALL_DISK_READ, x);
        return 0;
    }
    if (!sd_disk_call(PI3_CALL_DISK_INFO, x) || x[0] != SECTORS || x[1] != WRITABLE) return 1;
    if (sd_disk_call(PI3_CALL_DISK_WAIT + 1, x) || sd_disk_call(PI3_CALL_DISK_INFO - 1, x) || sd_disk_call(0x84000008, x)) return 1;
    const uint64_t top = PI3_PANIC_PA, ok = PI3_PHYS_BASE, big = UINT64_MAX;
    x[2] = ok;
    if (!sd_disk_call(PI3_CALL_DISK_WAIT, x) || x[0] != UINT64_MAX) return 1; /* nothing was started */
    for (uint64_t id = PI3_CALL_DISK_READ; id <= PI3_CALL_DISK_START; ++id) {
        refused(id, 0, ok, 0);
        refused(id, 0, ok, PIECE + 1);
        refused(id, 0, ok, big);
        refused(id, SECTORS, ok, 1);
        refused(id, SECTORS - 1, ok, 2);
        refused(id, big, ok, 1);
        refused(id, big - 1, ok, 8);
        refused(id, 1ULL << 32, ok, 1);
        refused(id, 0, 0, 1);
        refused(id, 0, ok - 64, 1);
        refused(id, 0, ok + 4, 1);
        refused(id, 0, top - 448, 1);
        refused(id, 0, top - 127 * 512, PIECE);
        refused(id, 0, top, 1);
        refused(id, 0, 0x3f300000, 1); /* the card controller itself */
        refused(id, 0, big - 63, 1);
        refused(id, 0, ok + (1ULL << 32), 1);
    }
    static uint32_t memory[32] __attribute__((aligned(64)));
    for (unsigned i = 0; i < 32u; ++i)
        if (whole_lines(memory + i) != (i % 16u == 0)) return 1;
    if (!WRITABLE) refused(PI3_CALL_DISK_WRITE, 0, ok, 1); /* a disk built read-only stays read-only */
    puts("ok");
    return 0;
}
