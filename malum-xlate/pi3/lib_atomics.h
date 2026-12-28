/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/* Branches around the atomic instructions of the shared libraries, from the table that lib_atomics.py makes. */
#define PI3_LIB_ATOMICS_PA 0x07e90000ULL /* below topOfKernelData, so XNU leaves it alone; also in build_card_pi3.py */
#define LIB_ATOMICS_MAGIC  0x31414c4d554c414dULL

typedef struct {
    uint64_t magic, base; /* the cache's first address, as Apple built it */
    uint64_t slide;       /* how far this boot has moved it; 1: not known yet */
    uint32_t hole, hole_bytes; /* where the detours go, from base; how much of it is used */
    uint32_t slots, anchors, code, unused; /* code: where the detours are in this table */
    struct {
        uint32_t site, words[8]; /* an address, from base, and what is there from 16 bytes before it */
    } anchor[4];
    struct {
        uint32_t site, detour; /* from base */
    } slot[];
} LibAtomics;

/* The program at PC trapped on W, which the kernel sees at KVA. Returns 1 if it was replaced: run it again. */
int pi3_lib_atomics(LibAtomics *t, uint64_t pc, uint64_t kva, uint32_t w);
