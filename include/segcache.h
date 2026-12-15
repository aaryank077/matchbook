/*
 * A small cache of journal-segment blocks with clock (second-chance)
 * replacement, the eviction policy of the Pintos frame table (CMSC 23000
 * project 3) applied to journal reads instead of physical pages.
 *
 * Each frame holds one 4 KB block (128 records) of one segment. A lookup sets
 * the frame's accessed bit. On a miss, a free frame is used if there is one;
 * otherwise the hand sweeps the frames, clearing accessed bits, and evicts
 * the first frame whose bit was already clear. A block read once and never
 * again is evicted on the next sweep; one that keeps being read survives.
 * Blocks are never dirty (appends write through to the file and update a
 * cached copy in place), so eviction never writes, unlike Pintos' swap-out.
 *
 * Single-threaded: the WAL that owns it is.
 */
#ifndef MB_SEGCACHE_H
#define MB_SEGCACHE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "journal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SC_BLOCK_RECORDS 128
#define SC_BLOCK_BYTES (SC_BLOCK_RECORDS * JR_RECORD_SIZE)

typedef struct sc_frame {
    uint64_t seg; /* segment id (its first sequence number) */
    uint32_t blk; /* block index within the segment */
    uint32_t len; /* valid bytes, < SC_BLOCK_BYTES for the last block of a segment */
    uint8_t in_use;
    uint8_t accessed;
    unsigned char *data;
} sc_frame;

typedef struct segcache {
    sc_frame *frames;
    unsigned char *slab;
    size_t nframes;
    size_t hand;
    uint64_t hits, misses, evictions;
} segcache;

/* Reads up to SC_BLOCK_BYTES of block `blk` of segment `seg` into buf. Returns bytes read or -1. */
typedef ssize_t (*sc_load_fn)(void *ctx, uint64_t seg, uint32_t blk, unsigned char *buf);

int sc_init(segcache *c, size_t nframes);
void sc_destroy(segcache *c);

/* Returns the cached block (loading it on a miss) and its valid length, or NULL if the load failed. */
const unsigned char *sc_get(segcache *c, uint64_t seg, uint32_t blk, size_t *len, sc_load_fn load, void *ctx);

/* An append wrote `n` bytes at `inner` within block `blk`: update the cached copy, if any. */
void sc_write_through(segcache *c, uint64_t seg, uint32_t blk, size_t inner, const void *data, size_t n);

/* Drops every cached block of `seg` (deleted or truncated), or only blocks >= from_blk. */
void sc_invalidate(segcache *c, uint64_t seg, uint32_t from_blk);

#ifdef __cplusplus
}
#endif

#endif
