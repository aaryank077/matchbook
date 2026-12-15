#include "wal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "snapshot.h" /* fsync_parent_dir */

#define SNAPSHOT_NAME "snapshot.mbs"

/* ---- small helpers ---------------------------------------------------- */

static int fail(wal *w, const char *fmt, ...) {
    int saved = errno;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(w->err, sizeof w->err, fmt, ap);
    va_end(ap);
    errno = saved;
    return -1;
}

static void seg_path(const wal *w, uint64_t first, char *out, size_t n) {
    snprintf(out, n, "%s/seg-%020" PRIu64 ".log", w->dir, first);
}

static void snap_path(const wal *w, char *out, size_t n) {
    snprintf(out, n, "%s/" SNAPSHOT_NAME, w->dir);
}

static int fsync_dir(const wal *w) {
    int fd = open(w->dir, O_RDONLY);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

static int push_seg(wal *w, uint64_t first, uint64_t count) {
    if (w->nsegs == w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 16;
        wal_segment *s = realloc(w->segs, cap * sizeof *s);
        if (s == NULL) return -1;
        w->segs = s;
        w->cap = cap;
    }
    w->segs[w->nsegs++] = (wal_segment) {first, count};
    return 0;
}

static void close_reader(wal *w) {
    if (w->rd_fd >= 0) close(w->rd_fd);
    w->rd_fd = -1;
}

/* Deletes segment i's file and forgets it (shifting later entries down). */
static int delete_seg(wal *w, size_t i) {
    char path[PATH_MAX];
    seg_path(w, w->segs[i].first, path, sizeof path);
    if (w->rd_fd >= 0 && w->rd_seg == w->segs[i].first) close_reader(w);
    sc_invalidate(&w->cache, w->segs[i].first, 0);
    if (unlink(path) != 0 && errno != ENOENT) return -1;
    memmove(&w->segs[i], &w->segs[i + 1], (w->nsegs - i - 1) * sizeof *w->segs);
    w->nsegs--;
    return 0;
}

/* segcache loader: one block of one segment, read through a cached file descriptor. */
static ssize_t load_block(void *ctx, uint64_t seg, uint32_t blk, unsigned char *buf) {
    wal *w = ctx;
    if (w->f != NULL && w->nsegs > 0 && seg == w->segs[w->nsegs - 1].first && fflush(w->f) != 0) {
        return -1; /* appends may still sit in stdio's buffer */
    }
    if (w->rd_fd < 0 || w->rd_seg != seg) {
        close_reader(w);
        char path[PATH_MAX];
        seg_path(w, seg, path, sizeof path);
        w->rd_fd = open(path, O_RDONLY);
        if (w->rd_fd < 0) return -1;
        w->rd_seg = seg;
    }
    size_t done = 0;
    off_t off = (off_t) blk * SC_BLOCK_BYTES;
    while (done < SC_BLOCK_BYTES) {
        ssize_t n = pread(w->rd_fd, buf + done, SC_BLOCK_BYTES - done, off + (off_t) done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        done += (size_t) n;
    }
    return (ssize_t) done;
}

/* Reads record `r` (0-based within the segment) through the cache. 0 ok, 1 torn/corrupt, -1 I/O error. */
static int read_record(wal *w, uint64_t seg, uint64_t r, jr_record *rec) {
    uint32_t blk = (uint32_t) (r / SC_BLOCK_RECORDS);
    size_t inner = (size_t) (r % SC_BLOCK_RECORDS) * JR_RECORD_SIZE;
    size_t len;
    const unsigned char *data = sc_get(&w->cache, seg, blk, &len, load_block, w);
    if (data == NULL) return -1;
    if (len < inner + JR_RECORD_SIZE) return 1;
    return jr_decode(data + inner, rec) == 0 ? 0 : 1;
}

static int cmp_seg(const void *a, const void *b) {
    uint64_t x = ((const wal_segment *) a)->first, y = ((const wal_segment *) b)->first;
    return x < y ? -1 : x > y;
}

/* ---- recovery --------------------------------------------------------- */

static int list_segments(wal *w) {
    DIR *d = opendir(w->dir);
    if (d == NULL) return fail(w, "%s: %s", w->dir, strerror(errno));
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        uint64_t first;
        char tail[8];
        /* Names are exactly seg-<20 digits>.log. */
        if (strlen(e->d_name) != 28 || sscanf(e->d_name, "seg-%20" SCNu64 "%4s", &first, tail) != 2 ||
            strcmp(tail, ".log") != 0) {
            continue;
        }
        char path[PATH_MAX];
        seg_path(w, first, path, sizeof path);
        struct stat st;
        if (stat(path, &st) != 0 || push_seg(w, first, (uint64_t) st.st_size) != 0) {
            closedir(d);
            return fail(w, "%s: %s", path, strerror(errno));
        }
    }
    closedir(d);
    /* count holds the file size for now; recover() turns it into records. */
    if (w->nsegs > 1) qsort(w->segs, w->nsegs, sizeof *w->segs, cmp_seg); /* segs is NULL when empty */
    return 0;
}

static int recover(wal *w) {
    char path[PATH_MAX];
    uint64_t start = 0; /* first record not covered by the snapshot */

    snap_path(w, path, sizeof path);
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (unlink(tmp) == 0) {
        fsync_dir(w); /* a crash mid-snapshot; the previous snapshot (if any) still stands */
    }
    if (access(path, F_OK) == 0) {
        if (w->hooks.load_snapshot == NULL || w->hooks.load_snapshot(w->hooks.ctx, path, &start) != 0) {
            return fail(w, "%s: cannot load snapshot", path);
        }
        w->stats.snapshot_loaded = 1;
        w->stats.snapshot_seq = start;
    }

    if (list_segments(w) != 0) return -1;

    /* Segments entirely before the snapshot: compaction crashed before deleting them. */
    size_t i = 0;
    while (i < w->nsegs) {
        uint64_t records = w->segs[i].count / JR_RECORD_SIZE;
        if (w->stats.snapshot_loaded && w->segs[i].first + records <= start) {
            if (delete_seg(w, i) != 0) return fail(w, "delete covered segment: %s", strerror(errno));
            w->stats.covered_segments_removed++;
        } else {
            i++;
        }
    }

    uint64_t expect = start;
    for (i = 0; i < w->nsegs; i++) {
        wal_segment *s = &w->segs[i];
        uint64_t size = s->count;
        if (s->first > expect) {
            return fail(w, "journal records %" PRIu64 "..%" PRIu64 " are missing (no segment holds them)", expect,
                        s->first - 1);
        }
        uint64_t whole = size / JR_RECORD_SIZE;
        uint64_t good = expect - s->first; /* records before `expect` are covered by the snapshot */
        if (good > whole) {
            return fail(w, "segment %" PRIu64 " overlaps the one before it", s->first);
        }
        for (; good < whole; good++) {
            jr_record rec;
            int rc = read_record(w, s->first, good, &rec);
            if (rc < 0) return fail(w, "read segment %" PRIu64 ": %s", s->first, strerror(errno));
            if (rc > 0) break;
            if (w->hooks.replay) w->hooks.replay(w->hooks.ctx, &rec);
            w->stats.replayed++;
        }
        s->count = good;
        expect = s->first + good;
        if (good * JR_RECORD_SIZE < size) {
            /* Torn or corrupt record: keep what came before it, drop it and everything after. */
            seg_path(w, s->first, path, sizeof path);
            if (truncate(path, (off_t) (good * JR_RECORD_SIZE)) != 0) {
                return fail(w, "truncate %s: %s", path, strerror(errno));
            }
            sc_invalidate(&w->cache, s->first, (uint32_t) (good / SC_BLOCK_RECORDS));
            close_reader(w);
            w->stats.truncated_bytes += (size_t) (size - good * JR_RECORD_SIZE);
            while (w->nsegs > i + 1) {
                char later[PATH_MAX];
                seg_path(w, w->segs[i + 1].first, later, sizeof later);
                struct stat st;
                if (stat(later, &st) == 0) w->stats.truncated_bytes += (size_t) st.st_size;
                if (delete_seg(w, i + 1) != 0) return fail(w, "delete %s: %s", later, strerror(errno));
            }
            fsync_dir(w);
        }
    }
    w->next = expect;
    w->base = w->stats.snapshot_loaded ? start : (w->nsegs > 0 ? w->segs[0].first : 0);
    return 0;
}

static int open_active(wal *w) {
    char path[PATH_MAX];
    if (w->nsegs == 0) {
        if (push_seg(w, w->next, 0) != 0) return fail(w, "out of memory");
    }
    seg_path(w, w->segs[w->nsegs - 1].first, path, sizeof path);
    w->f = fopen(path, "ab");
    if (w->f == NULL) return fail(w, "%s: %s", path, strerror(errno));
    if (fsync_dir(w) != 0) return fail(w, "fsync %s: %s", w->dir, strerror(errno));
    return 0;
}

int wal_open(wal *w, const char *dir, const wal_config *cfg, const wal_hooks *hooks) {
    memset(w, 0, sizeof *w);
    w->rd_fd = -1;
    w->cfg = *cfg;
    if (w->cfg.segment_records == 0) w->cfg.segment_records = 1;
    if (w->cfg.fsync_every == 0) w->cfg.fsync_every = 1;
    w->hooks = *hooks;
    if (strlen(dir) >= sizeof w->dir - 40) {
        errno = ENAMETOOLONG;
        return fail(w, "%s: path too long", dir);
    }
    strcpy(w->dir, dir);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) return fail(w, "mkdir %s: %s", dir, strerror(errno));
    if (sc_init(&w->cache, cfg->cache_blocks) != 0) return fail(w, "out of memory");
    if (recover(w) != 0 || open_active(w) != 0) {
        int saved = errno;
        wal_close(w);
        errno = saved;
        return -1;
    }
    return 0;
}

/* ---- appending -------------------------------------------------------- */

int wal_sync(wal *w) {
    if (w->f == NULL) return 0;
    if (fflush(w->f) != 0 || fsync(fileno(w->f)) != 0) return fail(w, "sync: %s", strerror(errno));
    w->unsynced = 0;
    return 0;
}

/* Seals the active segment, compacts if it's time, and starts a new segment at w->next. */
static int roll(wal *w) {
    if (w->f != NULL) {
        if (wal_sync(w) != 0) return -1;
        int rc = fclose(w->f);
        w->f = NULL;
        if (rc != 0) return fail(w, "close segment: %s", strerror(errno));
    }

    uint64_t first = w->next;
    if (w->cfg.snapshot_every != 0 && w->hooks.save_snapshot != NULL &&
        (first / w->cfg.segment_records) % w->cfg.snapshot_every == 0) {
        char path[PATH_MAX];
        snap_path(w, path, sizeof path);
        /* Snapshot first: until it is durable, the segments are the only copy. */
        if (w->hooks.save_snapshot(w->hooks.ctx, path, first) != 0) {
            return fail(w, "snapshot at %" PRIu64 ": %s", first, strerror(errno));
        }
        w->stats.snapshots_written++;
        while (w->nsegs > 0) {
            if (delete_seg(w, 0) != 0) return fail(w, "delete segment: %s", strerror(errno));
            w->stats.segments_deleted++;
        }
        w->base = first;
    }
    if (push_seg(w, first, 0) != 0) return fail(w, "out of memory");
    return open_active(w);
}

int wal_append(wal *w, const jr_record *rec) {
    if (w->f == NULL) {
        errno = EBADF;
        return fail(w, "append after a failed roll");
    }
    if (w->segs[w->nsegs - 1].count >= w->cfg.segment_records && roll(w) != 0) {
        return -1;
    }
    wal_segment *s = &w->segs[w->nsegs - 1];
    unsigned char buf[JR_RECORD_SIZE];
    jr_encode(rec, buf);
    if (fwrite(buf, 1, sizeof buf, w->f) != sizeof buf) return fail(w, "append: %s", strerror(errno));
    sc_write_through(&w->cache, s->first, (uint32_t) (s->count / SC_BLOCK_RECORDS),
                     (size_t) (s->count % SC_BLOCK_RECORDS) * JR_RECORD_SIZE, buf, sizeof buf);
    s->count++;
    w->next++;
    if (++w->unsynced >= w->cfg.fsync_every) return wal_sync(w);
    return 0;
}

/* ---- reading ---------------------------------------------------------- */

int wal_read(wal *w, uint64_t seq, jr_record *rec) {
    if (seq < w->base || seq >= w->next) return 1;
    size_t lo = 0, hi = w->nsegs; /* last segment with first <= seq */
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (w->segs[mid].first <= seq) lo = mid;
        else hi = mid;
    }
    const wal_segment *s = &w->segs[lo];
    if (seq < s->first || seq >= s->first + s->count) return 1;
    int rc = read_record(w, s->first, seq - s->first, rec);
    if (rc != 0) return fail(w, "record %" PRIu64 " unreadable", seq);
    return 0;
}

int wal_close(wal *w) {
    int rc = 0;
    if (w->f != NULL) {
        if (wal_sync(w) != 0) rc = -1;
        if (fclose(w->f) != 0) rc = -1;
        w->f = NULL;
    }
    close_reader(w);
    sc_destroy(&w->cache);
    free(w->segs);
    w->segs = NULL;
    w->nsegs = w->cap = 0;
    return rc;
}
