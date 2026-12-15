#include "snapshot.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ifile.h"
#include "journal.h" /* crc32 */
#include "le.h"

static const char MAGIC[8] = {'M', 'B', 'S', 'N', 'A', 'P', '0', '1'};

#define BATCH_ORDERS 2048 /* 48 KB of order records per write */

int fsync_parent_dir(const char *path) {
    char dir[PATH_MAX];
    const char *slash = strrchr(path, '/');
    if (slash == NULL) {
        strcpy(dir, ".");
    } else if (slash == path) {
        strcpy(dir, "/");
    } else {
        size_t n = (size_t) (slash - path);
        if (n >= sizeof dir) {
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(dir, path, n);
        dir[n] = '\0';
    }
    int fd = open(dir, O_RDONLY);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

/* ---- save ------------------------------------------------------------- */

typedef struct save_ctx {
    ifile *f;
    unsigned char buf[BATCH_ORDERS * SNAP_ORDER_SIZE];
    size_t buffered; /* orders in buf */
    uint64_t count;
    uint64_t off; /* next write offset */
    uint32_t crc_state;
    int failed;
} save_ctx;

/* crc32() takes the whole buffer at once, so the payload CRC is a CRC of per-batch CRCs. */
static void flush_batch(save_ctx *s) {
    if (s->buffered == 0 || s->failed) return;
    size_t bytes = s->buffered * SNAP_ORDER_SIZE;
    if (ifile_write_at(s->f, s->buf, bytes, s->off) != (ssize_t) bytes) {
        s->failed = 1;
        return;
    }
    unsigned char pair[8];
    put_u32(pair, s->crc_state);
    put_u32(pair + 4, crc32(s->buf, bytes));
    s->crc_state = crc32(pair, sizeof pair);
    s->off += bytes;
    s->buffered = 0;
}

static void save_order(void *ctx, uint64_t id, mb_side side, int64_t price, uint32_t qty) {
    save_ctx *s = ctx;
    unsigned char *p = s->buf + s->buffered * SNAP_ORDER_SIZE;
    memset(p, 0, SNAP_ORDER_SIZE);
    put_u64(p, id);
    put_u64(p + 8, (uint64_t) price);
    put_u32(p + 16, qty);
    p[20] = (unsigned char) side;
    s->count++;
    if (++s->buffered == BATCH_ORDERS) flush_batch(s);
}

snap_status snapshot_save(const mb_book *book, const char *path, uint64_t seq) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int) sizeof tmp) {
        errno = ENAMETOOLONG;
        return SNAP_IO;
    }
    ifile f;
    if (ifile_create(&f, tmp) != 0) return SNAP_IO;

    save_ctx *s = calloc(1, sizeof *s); /* 48 KB: too big for some thread stacks */
    if (s == NULL) {
        ifile_close(&f);
        unlink(tmp);
        return SNAP_IO;
    }
    s->f = &f;
    s->off = SNAP_HEADER_SIZE;
    mb_for_each_order(book, save_order, s);
    flush_batch(s);
    int failed = s->failed;
    uint64_t count = s->count;
    uint32_t crc_state = s->crc_state;
    free(s);

    unsigned char hdr[SNAP_HEADER_SIZE];
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, MAGIC, sizeof MAGIC);
    put_u64(hdr + 8, seq);
    put_u64(hdr + 16, (uint64_t) mb_max_price(book));
    put_u64(hdr + 24, count);
    put_u32(hdr + 32, crc_state);

    /* The header goes in last, then ifile_commit makes the length durable only after all of it. */
    if (failed || ifile_write_at(&f, hdr, sizeof hdr, 0) != (ssize_t) sizeof hdr || ifile_commit(&f) != 0) {
        int saved = errno;
        ifile_close(&f);
        unlink(tmp);
        errno = saved;
        return SNAP_IO;
    }
    if (ifile_close(&f) != 0 || rename(tmp, path) != 0 || fsync_parent_dir(path) != 0) {
        return SNAP_IO;
    }
    return SNAP_OK;
}

/* ---- load ------------------------------------------------------------- */

snap_status snapshot_load(mb_book *book, const char *path, uint64_t *seq) {
    if (mb_order_count(book) != 0) return SNAP_MISMATCH;
    ifile f;
    if (ifile_open(&f, path) != 0) {
        return errno == EINVAL ? SNAP_CORRUPT : SNAP_IO;
    }

    snap_status st = SNAP_OK;
    unsigned char hdr[SNAP_HEADER_SIZE];
    uint64_t count = 0, len = ifile_length(&f);
    if (ifile_read_at(&f, hdr, sizeof hdr, 0) != (ssize_t) sizeof hdr || memcmp(hdr, MAGIC, sizeof MAGIC) != 0) {
        st = SNAP_CORRUPT;
        goto done;
    }
    count = get_u64(hdr + 24);
    if (count > (len - SNAP_HEADER_SIZE) / SNAP_ORDER_SIZE || len != SNAP_HEADER_SIZE + count * SNAP_ORDER_SIZE) {
        st = SNAP_CORRUPT;
        goto done;
    }
    if ((int64_t) get_u64(hdr + 16) > mb_max_price(book)) {
        st = SNAP_MISMATCH;
        goto done;
    }

    /* Two passes: verify the checksum before touching the book, then load. */
    unsigned char *buf = malloc(BATCH_ORDERS * SNAP_ORDER_SIZE);
    if (buf == NULL) {
        st = SNAP_IO;
        goto done;
    }
    for (int pass = 0; pass < 2 && st == SNAP_OK; pass++) {
        uint32_t crc_state = 0;
        for (uint64_t done = 0; done < count;) {
            size_t n = count - done < BATCH_ORDERS ? (size_t) (count - done) : BATCH_ORDERS;
            size_t bytes = n * SNAP_ORDER_SIZE;
            if (ifile_read_at(&f, buf, bytes, SNAP_HEADER_SIZE + done * SNAP_ORDER_SIZE) != (ssize_t) bytes) {
                st = SNAP_IO;
                break;
            }
            if (pass == 0) {
                unsigned char pair[8];
                put_u32(pair, crc_state);
                put_u32(pair + 4, crc32(buf, bytes));
                crc_state = crc32(pair, sizeof pair);
            } else {
                for (size_t i = 0; i < n; i++) {
                    const unsigned char *p = buf + i * SNAP_ORDER_SIZE;
                    mb_side side = p[20] == MB_SELL ? MB_SELL : MB_BUY;
                    int64_t price = (int64_t) get_u64(p + 8);
                    /* Bids load first, so an ask at or below the best bid would trade. */
                    if (p[20] > MB_SELL || (side == MB_SELL && mb_best_bid(book) != 0 && price <= mb_best_bid(book)) ||
                        mb_limit(book, get_u64(p), side, price, get_u32(p + 16)) != MB_OK) {
                        st = SNAP_MISMATCH;
                        break;
                    }
                }
            }
            done += n;
            if (st != SNAP_OK) break;
        }
        if (pass == 0 && st == SNAP_OK && crc_state != get_u32(hdr + 32)) {
            st = SNAP_CORRUPT;
        }
    }
    free(buf);
    if (st == SNAP_OK && seq != NULL) *seq = get_u64(hdr + 8);

done:
    ifile_close(&f);
    return st;
}

const char *snapshot_status_str(snap_status s) {
    switch (s) {
        case SNAP_OK: return "ok";
        case SNAP_IO: return strerror(errno);
        case SNAP_CORRUPT: return "corrupt snapshot";
        case SNAP_MISMATCH: return "snapshot does not fit this book";
    }
    return "?";
}
