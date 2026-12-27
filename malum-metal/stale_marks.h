#pragma once
/* Texture memory last written by a QuartzCore compute kernel that was not run: what it holds is stale, and a draw that
 * reads it is skipped. Keyed by the contents pointer, so texture views of the same storage match. A draw or a clear of
 * the whole texture ends the mark. When the table is full the first entry gives way. */
#include <stddef.h>

static const void *gRvCsDirty[24];
static int rv_cs_dirty(const void *p) {
    if (!p) return 0;
    for (int i = 0; i < 24; ++i)
        if (gRvCsDirty[i] == p) return 1;
    return 0;
}
static void rv_cs_mark(const void *p, int dirty) {
    if (!p) return;
    int freeSlot = -1;
    for (int i = 0; i < 24; ++i) {
        if (gRvCsDirty[i] == p) {
            if (!dirty) gRvCsDirty[i] = NULL;
            return;
        }
        if (!gRvCsDirty[i] && freeSlot < 0) freeSlot = i;
    }
    if (dirty) {
        if (freeSlot < 0) {
            for (int i = 0; i < 23; ++i)
                gRvCsDirty[i] = gRvCsDirty[i + 1];
            freeSlot = 23;
        }
        gRvCsDirty[freeSlot] = p;
    }
}
