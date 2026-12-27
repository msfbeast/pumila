/* SPDX-License-Identifier: MIT */
/* Runs inside macOS on the emulated Pi 3. Every check has one right answer, whatever the scheduling.
 * smp_guest THREADS SECONDS: repeats all parts until SECONDS have passed, at least once.
 * smp_guest memory: prints the kernel's page counts. */
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OPS 10000u    /* per thread; every one is emulated on the A53 */
#define REMAPS 600u   /* per thread, each time with every other thread reading */
#define FILL_ALL (240u << 20) /* shared out among the threads: most of what the RAMDisk leaves free */
#define PAGE 16384u

static unsigned threads;
static _Atomic unsigned waiting, phase, counting;
static _Alignas(16) uint64_t add_total, bits, swap_sum, cas_total, pair[2];
static uint8_t bytes[8];
static volatile uint64_t *_Atomic page;
static _Atomic uint64_t published, seen[4];

static _Noreturn void fail(const char *what, uint64_t got, uint64_t want) {
    printf("GUEST_SMP FAIL %s got=%llu want=%llu errno=%d\n", what, got, want, errno);
    fflush(stdout);
    _exit(1);
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void barrier(void) {
    const unsigned p = phase;
    if (atomic_fetch_add(&waiting, 1) + 1 == threads) {
        waiting = 0;
        atomic_fetch_add(&phase, 1);
    } else {
        while (phase == p) sched_yield();
    }
}

static void *atomics(void *arg) {
    const uint64_t me = (uint64_t)arg;
    uint64_t swapped = 0;
    barrier();
    for (uint64_t i = 1; i <= OPS; ++i) {
        uint64_t old, one = 1;
        __asm__ volatile(".arch_extension lse\nldaddal %1, %0, [%2]" : "=&r"(old) : "r"(one), "r"(&add_total) : "memory");
        if (old >= (uint64_t)OPS * threads) fail("ldadd", old, (uint64_t)OPS * threads);
        __asm__ volatile(".arch_extension lse\nldaddalb %w1, %w0, [%2]" : "=&r"(old) : "r"(one), "r"(&bytes[me]) : "memory");
        if ((uint8_t)old != (uint8_t)(i - 1)) fail("neighbouring bytes", old, (uint8_t)(i - 1));
        const uint64_t bit = 1ULL << (me * 16 + (i & 15));
        __asm__ volatile(".arch_extension lse\nldsetal %1, %0, [%2]" : "=&r"(old) : "r"(bit), "r"(&bits) : "memory");
        if (old & bit) fail("ldset", old, bit);
        __asm__ volatile(".arch_extension lse\nldclral %1, %0, [%2]" : "=&r"(old) : "r"(bit), "r"(&bits) : "memory");
        if (!(old & bit)) fail("ldclr", old, bit);
        /* What went in comes out exactly once. */
        __asm__ volatile(".arch_extension lse\nswpal %1, %0, [%2]" : "=&r"(old) : "r"(i), "r"(&swap_sum) : "memory");
        swapped += old;
        uint64_t want = atomic_load((_Atomic uint64_t *)&cas_total);
        for (;;) {
            uint64_t got = want;
            __asm__ volatile(".arch_extension lse\ncasal %0, %1, [%2]" : "+&r"(got) : "r"(want + 1), "r"(&cas_total) : "memory");
            if (got == want) break;
            want = got;
        }
        register uint64_t a0 __asm__("x0") = 0, a1 __asm__("x1") = ~0ULL;
        for (uint64_t e = 0;;) {
            register uint64_t n0 __asm__("x2") = e + 1, n1 __asm__("x3") = ~(e + 1);
            a0 = e;
            a1 = ~e;
            __asm__ volatile(".arch_extension lse\ncaspal x0, x1, x2, x3, [%4]"
                             : "+r"(a0), "+r"(a1) : "r"(n0), "r"(n1), "r"(pair) : "memory");
            const uint64_t low = a0, high = a1;
            if (low != ~high) fail("torn pair", low, ~high);
            if (low == e) break;
            e = low;
        }
    }
    return (void *)swapped;
}

/* One thread replaces a page while the others hold its translation: a CPU that kept the old one reads the old number. */
static void *remap(void *arg) {
    const uint64_t me = (uint64_t)arg;
    for (uint64_t turn = 1; turn <= (uint64_t)REMAPS * threads; ++turn) {
        if (turn % threads == me) {
            volatile uint64_t *p = page;
            if (mmap((void *)(uintptr_t)p, PAGE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) !=
                (void *)(uintptr_t)p) fail("mmap", 0, 0);
            for (unsigned i = 0; i < PAGE / 8; i += 512) {
                if (p[i]) fail("page not zero", p[i], 0);
                p[i] = turn;
            }
            if ((turn & 3) == 0 && mprotect((void *)(uintptr_t)p, PAGE, PROT_READ)) fail("mprotect", 0, 0);
            atomic_store(&published, turn);
        } else {
            while (atomic_load(&published) < turn) sched_yield();
        }
        for (unsigned i = 0; i < PAGE / 8; i += 512)
            if (page[i] != turn) fail("stale translation", page[i], turn);
        atomic_store(&seen[me], turn);
        for (unsigned t = 0; t < threads; ++t)
            while (atomic_load(&seen[t]) < turn) sched_yield();
    }
    return NULL;
}

/* Thread 0 keeps taking copy-on-write snapshots of a page that the others count in. Emulation writes through another
 * mapping, so an atomic must not land after the page was made read-only: that changes a snapshot or loses the count. */
static void *snapshot(void *arg) {
    const uint64_t me = (uint64_t)arg;
    uint64_t *const counter = (uint64_t *)(uintptr_t)page;
    barrier();
    if (me) {
        for (unsigned i = 0; i < OPS; ++i) {
            uint64_t old;
            __asm__ volatile(".arch_extension lse\nldaddal %1, %0, [%2]" : "=&r"(old) : "r"(1ULL), "r"(counter) : "memory");
        }
        atomic_fetch_add(&counting, -1);
        return NULL;
    }
    uint64_t last = 0, taken = 0;
    while (counting > 1) {
        mach_vm_address_t copy = 0;
        vm_prot_t cur, max;
        const kern_return_t kr = mach_vm_remap(mach_task_self(), &copy, PAGE, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                               (mach_vm_address_t)counter, TRUE, &cur, &max, VM_INHERIT_NONE);
        if (kr) fail("mach_vm_remap", (uint64_t)kr, 0);
        const volatile uint64_t *const frozen = (const volatile uint64_t *)copy;
        const uint64_t first = *frozen;
        if (first < last) fail("snapshot went back", first, last);
        last = first;
        for (unsigned i = 0; i < 200; ++i)
            if (*frozen != first) fail("snapshot changed", *frozen, first);
        if (mach_vm_deallocate(mach_task_self(), copy, PAGE)) fail("mach_vm_deallocate", 0, 0);
        ++taken;
    }
    return (void *)taken;
}

static void *fill(void *arg) {
    const uint64_t me = (uint64_t)arg;
    const uint64_t size = FILL_ALL / threads;
    for (uint64_t round = 0; round < 2; ++round) {
        uint64_t *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (m == MAP_FAILED) fail("fill mmap", 0, 0);
        const uint64_t salt = (me + 1) << 56 | round << 48;
        for (uint64_t i = 0; i < size / 8; i += 8) m[i] = salt | i;
        for (uint64_t i = 0; i < size / 8; i += 8)
            if (m[i] != (salt | i)) fail("memory", m[i], salt | i);
        if (munmap(m, size)) fail("munmap", 0, 0);
    }
    return NULL;
}

static void *spawn(void *arg) {
    (void)arg;
    extern char **environ;
    char *const argv[] = {"smp_guest", "child", NULL};
    for (unsigned i = 0; i < 3; ++i) {
        pid_t pid;
        int status = 0;
        const int rc = posix_spawn(&pid, "/usr/bin/smp_guest", NULL, NULL, argv, environ);
        if (rc) fail("spawn", (uint64_t)rc, 0);
        while (waitpid(pid, &status, 0) < 0)
            if (errno != EINTR) fail("waitpid", 0, 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 42) fail("child status", (uint64_t)status, 42u << 8);
    }
    return NULL;
}

static uint64_t run(const char *name, void *(*fn)(void *)) {
    pthread_t t[4];
    uint64_t sum = 0;
    const double start = now();
    for (uint64_t i = 0; i < threads; ++i)
        if (pthread_create(&t[i], NULL, fn, (void *)i)) fail("pthread_create", i, 0);
    for (unsigned i = 0; i < threads; ++i) {
        void *r;
        if (pthread_join(t[i], &r)) fail("pthread_join", i, 0);
        sum += (uint64_t)r;
    }
    printf("GUEST_SMP %s threads=%u seconds=%.3f\n", name, threads, now() - start);
    return sum;
}

static int memory(void) {
    vm_statistics64_data_t v;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    const kern_return_t kr = host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&v, &n);
    if (kr != KERN_SUCCESS) fail("host_statistics64", (uint64_t)kr, 0);
    printf("GUEST_MEMORY free=%u wired=%u active=%u inactive=%u compressor=%u end\n", v.free_count, v.wire_count,
           v.active_count, v.inactive_count, v.compressor_page_count);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "memory")) return memory();
    if (argc == 2 && !strcmp(argv[1], "child")) return 42;
    if (argc != 3 || (threads = (unsigned)atoi(argv[1])) < 1 || threads > 4) return 2;
    const double end = now() + atof(argv[2]);
    unsigned rounds = 0;
    page = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (page == MAP_FAILED) fail("mmap", 0, 0);
    do {
        const uint64_t ops = (uint64_t)OPS * threads;
        add_total = bits = swap_sum = cas_total = pair[0] = 0;
        pair[1] = ~0ULL;
        memset(bytes, 0, sizeof bytes);
        const uint64_t swapped = run("atomics", atomics) + swap_sum;
        if (add_total != ops) fail("ldadd total", add_total, ops);
        if (cas_total != ops) fail("cas total", cas_total, ops);
        if (pair[0] != ops || pair[1] != ~ops) fail("casp total", pair[0], ops);
        if (bits) fail("bits left", bits, 0);
        if (swapped != (uint64_t)threads * OPS * (OPS + 1) / 2) fail("swp sum", swapped, (uint64_t)threads * OPS * (OPS + 1) / 2);
        published = 0;
        for (unsigned i = 0; i < 4; ++i) seen[i] = 0;
        run("remap", remap);
        if (threads > 1) {
            if (mprotect((void *)(uintptr_t)page, PAGE, PROT_READ | PROT_WRITE)) fail("mprotect", 0, 0);
            page[0] = 0;
            counting = threads;
            const uint64_t taken = run("snapshot", snapshot);
            if (page[0] != (uint64_t)(threads - 1) * OPS) fail("counts lost", page[0], (uint64_t)(threads - 1) * OPS);
            printf("GUEST_SMP snapshots=%llu\n", taken);
        }
        run("fill", fill);
        run("spawn", spawn);
        printf("GUEST_SMP round=%u\n", ++rounds);
        fflush(stdout);
    } while (now() < end);
    printf("GUEST_SMP PASS threads=%u rounds=%u\n", threads, rounds);
    return 0;
}
