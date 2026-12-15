/*
 * Book snapshots: every resting order, in price-time order, written to an
 * indexed file (ifile.h) so the journal before the snapshot can be deleted.
 *
 * Payload layout (little-endian):
 *   0  magic "MBSNAP01" (8)   8  seq (8): journal records the snapshot covers
 *   16 max_price (8)          24 order count (8)
 *   32 crc32 of the order records (4)   36 reserved (4)
 *   40 orders, 24 bytes each: id (8) price (8) qty (4) side (1) reserved (3)
 *
 * snapshot_save writes `path` + ".tmp", commits it (data first, then the
 * inode with its length), renames it over `path` and fsyncs the directory. A
 * crash at any point leaves either the old snapshot or the new one, never a
 * mix. Loading re-adds the orders with mb_limit in the saved order, which
 * restores time priority within each price.
 */
#ifndef MB_SNAPSHOT_H
#define MB_SNAPSHOT_H

#include <stdint.h>

#include "book.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SNAP_OK = 0,
    SNAP_IO = -1,       /* see errno */
    SNAP_CORRUPT = -2,  /* bad magic, length or checksum */
    SNAP_MISMATCH = -3, /* book not empty, price out of range, or the orders would cross */
} snap_status;

#define SNAP_HEADER_SIZE 40
#define SNAP_ORDER_SIZE 24

snap_status snapshot_save(const mb_book *book, const char *path, uint64_t seq);

/* `book` must be empty. On failure the book may hold some of the orders. */
snap_status snapshot_load(mb_book *book, const char *path, uint64_t *seq);

const char *snapshot_status_str(snap_status s);

/* fsyncs the directory containing `path`, so a rename or unlink in it is durable. */
int fsync_parent_dir(const char *path);

#ifdef __cplusplus
}
#endif

#endif
