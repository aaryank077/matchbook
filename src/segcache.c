#include "segcache.h"

#include <stdlib.h>
#include <string.h>

int sc_init(segcache *c, size_t nframes) {
    memset(c, 0, sizeof *c);
    if (nframes == 0) nframes = 1;
    c->frames = calloc(nframes, sizeof *c->frames);
    c->slab = malloc(nframes * SC_BLOCK_BYTES);
    if (c->frames == NULL || c->slab == NULL) {
        sc_destroy(c);
        return -1;
    }
    c->nframes = nframes;
    for (size_t i = 0; i < nframes; i++) c->frames[i].data = c->slab + i * SC_BLOCK_BYTES;
    return 0;
}

void sc_destroy(segcache *c) {
    free(c->frames);
    free(c->slab);
    c->frames = NULL;
    c->slab = NULL;
    c->nframes = 0;
}

static sc_frame *find(segcache *c, uint64_t seg, uint32_t blk) {
    for (size_t i = 0; i < c->nframes; i++) {
        sc_frame *f = &c->frames[i];
        if (f->in_use && f->seg == seg && f->blk == blk) return f;
    }
    return NULL;
}

/* A free frame if there is one, else the clock's victim. Always succeeds: nothing is pinned. */
static sc_frame *claim(segcache *c) {
    for (size_t i = 0; i < c->nframes; i++) {
        if (!c->frames[i].in_use) return &c->frames[i];
    }
    /* Two sweeps at most: the first may only clear accessed bits. */
    for (;;) {
        sc_frame *f = &c->frames[c->hand];
        c->hand = (c->hand + 1) % c->nframes;
        if (f->accessed) {
            f->accessed = 0; /* second chance */
            continue;
        }
        c->evictions++;
        f->in_use = 0;
        return f;
    }
}

const unsigned char *sc_get(segcache *c, uint64_t seg, uint32_t blk, size_t *len, sc_load_fn load, void *ctx) {
    sc_frame *f = find(c, seg, blk);
    if (f != NULL) {
        c->hits++;
        f->accessed = 1;
        *len = f->len;
        return f->data;
    }
    c->misses++;
    f = claim(c);
    ssize_t n = load(ctx, seg, blk, f->data);
    if (n < 0) return NULL;
    f->seg = seg;
    f->blk = blk;
    f->len = (uint32_t) n;
    f->in_use = 1;
    /* A newly loaded block starts with its bit clear, like a page that was
     * just faulted in: it survives a sweep only if it is used again. */
    f->accessed = 0;
    *len = f->len;
    return f->data;
}

void sc_write_through(segcache *c, uint64_t seg, uint32_t blk, size_t inner, const void *data, size_t n) {
    sc_frame *f = find(c, seg, blk);
    if (f == NULL) return;
    if (inner > f->len) {
        /* A gap would mean the cached copy missed earlier appends; drop it rather than guess. */
        f->in_use = 0;
        return;
    }
    memcpy(f->data + inner, data, n);
    if (inner + n > f->len) f->len = (uint32_t) (inner + n);
}

void sc_invalidate(segcache *c, uint64_t seg, uint32_t from_blk) {
    for (size_t i = 0; i < c->nframes; i++) {
        sc_frame *f = &c->frames[i];
        if (f->in_use && f->seg == seg && f->blk >= from_blk) f->in_use = 0;
    }
}
