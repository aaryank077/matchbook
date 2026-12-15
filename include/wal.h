/*
 * Segmented write-ahead log with snapshots and compaction.
 *
 * The single-file journal (journal.h) grows forever and replays from the
 * first order on every restart. The WAL bounds both. It lives in a directory:
 *
 *   seg-<first seq>.log   fixed-size segments of journal records (same 32-byte
 *                         CRC'd format as journal.h); records are numbered from 0
 *   snapshot.mbs          the book as of some sequence number S (snapshot.h)
 *
 * Appends go to the newest segment. When it holds segment_records records it
 * is sealed (fsynced, closed) and a new one starts. Every snapshot_every-th
 * seal also compacts: the book is saved as a snapshot covering everything
 * before the new segment, then the sealed segments are deleted. The book is
 * saved *before* anything is deleted, and the snapshot replaces the old one
 * atomically, so a crash at any step loses nothing.
 *
 * Recovery: delete a half-written snapshot.mbs.tmp; load the snapshot (if
 * any); delete segments it fully covers (left by a crash between the
 * snapshot and the deletes); replay the remaining records from S on; and at
 * the first torn or corrupt record, truncate that segment and delete any
 * after it, the same rule as journal.h. Segments must be contiguous; a
 * missing one is reported as an error rather than silently skipped.
 *
 * All segment reads, recovery included, go through a clock-replacement block
 * cache (segcache.h). wal_read(seq) fetches any retained record by number,
 * the way an exchange feed's retransmission request (SoupBinTCP/MoldUDP)
 * replays a gap. Single-threaded.
 */
#ifndef MB_WAL_H
#define MB_WAL_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "journal.h"
#include "segcache.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wal_config {
    uint32_t segment_records; /* records per segment */
    uint32_t snapshot_every;  /* compact on every Nth sealed segment; 0 = never */
    unsigned fsync_every;     /* group commit, as in journal.h */
    size_t cache_blocks;      /* segcache frames (4 KB each) */
} wal_config;

typedef struct wal_hooks {
    void (*replay)(void *ctx, const jr_record *rec);
    /* Load the snapshot at `path` into the (empty) state; return 0 and set *seq. */
    int (*load_snapshot)(void *ctx, const char *path, uint64_t *seq);
    /* Atomically save the current state, which covers records [0, seq), at `path`. 0 on success. */
    int (*save_snapshot)(void *ctx, const char *path, uint64_t seq);
    void *ctx;
} wal_hooks;

typedef struct wal_segment {
    uint64_t first; /* sequence number of its first record */
    uint64_t count; /* records in it */
} wal_segment;

typedef struct wal_stats {
    int snapshot_loaded;
    uint64_t snapshot_seq;
    size_t replayed;
    size_t truncated_bytes;
    size_t covered_segments_removed; /* leftovers from a crash during compaction */
    uint64_t snapshots_written;
    uint64_t segments_deleted;
} wal_stats;

typedef struct wal {
    char dir[PATH_MAX - 64]; /* room for "/seg-<20 digits>.log" within PATH_MAX */
    wal_config cfg;
    wal_hooks hooks;
    wal_segment *segs; /* oldest first; the last is the active one */
    size_t nsegs, cap;
    FILE *f;           /* active segment */
    uint64_t base;     /* oldest retained sequence number */
    uint64_t next;     /* sequence number of the next append */
    unsigned unsynced;
    int rd_fd;         /* read handle for the segment rd_seg */
    uint64_t rd_seg;
    segcache cache;
    wal_stats stats;
    char err[256];
} wal;

/* Recovers `dir` (creating it if needed) and positions for appending. 0 on success; -1 with w->err set. */
int wal_open(wal *w, const char *dir, const wal_config *cfg, const wal_hooks *hooks);

int wal_append(wal *w, const jr_record *rec);

/* 0 and *rec filled if `seq` is retained, 1 if it was compacted away or not written yet, -1 on error. */
int wal_read(wal *w, uint64_t seq, jr_record *rec);

int wal_sync(wal *w);
int wal_close(wal *w);

#ifdef __cplusplus
}
#endif

#endif
