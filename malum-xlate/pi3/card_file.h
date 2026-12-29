/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/* A file that is already on the card, for EL2 to write into: in the top folder of the FAT32 volume in the first
 * partition, in a few pieces at most, and starting with a known text. Nothing outside it is ever written. */
#define CARD_FILE_PIECES 32u
typedef struct {
    uint32_t blocks, pieces; /* 0 blocks: no such file */
    struct {
        uint32_t block, lba; /* of the file, of the card */
    } piece[CARD_FILE_PIECES + 1u]; /* the last one is only an end */
} CardFile;

/* NAME has the 11 characters of a folder entry. Hold the card's lock, except before other CPUs run. */
void card_file_find(CardFile *f, const char *name, const char *start);
int card_file_write(const CardFile *f, uint32_t block, uint32_t *from, uint32_t blocks);
