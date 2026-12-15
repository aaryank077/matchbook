#include "ifile.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "journal.h" /* crc32 */
#include "le.h"

#define IF_MAGIC 0x4649424Du /* "MBIF" */
#define IF_VERSION 1u

/*
 * Inode layout (block 0, 4096 bytes):
 *   0 magic (4)   4 version (4)   8 length (8)   16 nblocks (4)   20 reserved (4)
 *   24 pointers (1017 x 4): 1015 direct, then indirect, then doubly indirect
 *   4092 crc32 of bytes 0..4091
 * The inode is written in place, which a host file system may tear. The CRC
 * makes a torn inode fail to open rather than read back wrong; snapshot.c
 * only commits fresh files and renames them into place, so that never costs
 * the previous snapshot.
 */
#define IF_PTR_OFFSET 24
#define IF_CRC_OFFSET (IF_BLOCK_SIZE - 4)

/* ---- raw I/O ---------------------------------------------------------- */

static ssize_t pread_full(int fd, void *buf, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, (char *) buf + done, len - done, off + (off_t) done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        done += (size_t) n;
    }
    return (ssize_t) done;
}

static int pwrite_full(int fd, const void *buf, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, (const char *) buf + done, len - done, off + (off_t) done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t) n;
    }
    return 0;
}

static off_t block_off(uint32_t blockno) {
    return (off_t) blockno * IF_BLOCK_SIZE;
}

/* ---- pointer blocks (two-slot LRU cache) ------------------------------- */

static int flush_slot(ifile *f, if_ptrcache *c) {
    if (c->blockno == 0 || !c->dirty) {
        return 0;
    }
    unsigned char raw[IF_BLOCK_SIZE];
    for (int i = 0; i < IF_PTRS_PER_BLOCK; i++) put_u32(raw + 4 * i, c->ptr[i]);
    if (pwrite_full(f->fd, raw, sizeof raw, block_off(c->blockno)) != 0) {
        return -1;
    }
    c->dirty = 0;
    return 0;
}

static int flush_ptrcache(ifile *f) {
    for (int i = 0; i < 2; i++) {
        if (flush_slot(f, &f->pc[i]) != 0) return -1;
    }
    return 0;
}

/*
 * Returns the cached copy of pointer block `blockno`, loading it unless
 * `fresh` (a just-allocated block, which starts as all holes). NULL on error.
 * The returned slot stays valid until the next call that loads a *different*
 * block twice, since the other slot is evicted first.
 */
static if_ptrcache *ptrblock(ifile *f, uint32_t blockno, int fresh) {
    for (int i = 0; i < 2; i++) {
        if (f->pc[i].blockno == blockno) {
            f->pc[i].lru = ++f->tick;
            return &f->pc[i];
        }
    }
    if_ptrcache *c = f->pc[0].lru <= f->pc[1].lru ? &f->pc[0] : &f->pc[1];
    if (flush_slot(f, c) != 0) {
        return NULL;
    }
    c->blockno = 0;
    if (fresh) {
        memset(c->ptr, 0, sizeof c->ptr);
        c->dirty = 1;
    } else {
        unsigned char raw[IF_BLOCK_SIZE];
        ssize_t n = pread_full(f->fd, raw, sizeof raw, block_off(blockno));
        if (n < 0) return NULL;
        memset(raw + n, 0, sizeof raw - (size_t) n);
        for (int i = 0; i < IF_PTRS_PER_BLOCK; i++) c->ptr[i] = get_u32(raw + 4 * i);
        c->dirty = 0;
    }
    c->blockno = blockno;
    c->lru = ++f->tick;
    return c;
}

static int alloc_block(ifile *f, uint32_t *out) {
    if (f->nblocks == UINT32_MAX) {
        errno = ENOSPC;
        return -1;
    }
    *out = f->nblocks++;
    f->inode_dirty = 1;
    return 0;
}

/*
 * Makes sure *slot names a pointer block, allocating a fresh one if it is a
 * hole and `alloc` is set. Returns 1 if there is a block, 0 for a hole, -1 on
 * error. `slot` may point into a cache slot, so it is written before any
 * other block is loaded.
 */
static int ensure_ptrblock(ifile *f, uint32_t *slot, if_ptrcache *owner, int alloc) {
    if (*slot != 0) return 1;
    if (!alloc) return 0;
    uint32_t b;
    if (alloc_block(f, &b) != 0) return -1;
    *slot = b;
    if (owner != NULL) owner->dirty = 1;
    else f->inode_dirty = 1;
    return ptrblock(f, b, 1) != NULL ? 1 : -1;
}

/*
 * Maps logical block `idx` to its host block. *out = 0 for a hole (when not
 * allocating). *fresh is set when the data block was just allocated.
 */
static int map_block(ifile *f, uint64_t idx, int alloc, uint32_t *out, int *fresh) {
    uint32_t *slot;
    if_ptrcache *owner = NULL;
    *fresh = 0;
    *out = 0;

    if (idx < IF_DIRECT) {
        slot = &f->ptr[idx];
    } else if ((idx -= IF_DIRECT) < IF_PTRS_PER_BLOCK) {
        int r = ensure_ptrblock(f, &f->ptr[IF_INDIRECT_SLOT], NULL, alloc);
        if (r <= 0) return r;
        owner = ptrblock(f, f->ptr[IF_INDIRECT_SLOT], 0);
        if (owner == NULL) return -1;
        slot = &owner->ptr[idx];
    } else {
        idx -= IF_PTRS_PER_BLOCK;
        int r = ensure_ptrblock(f, &f->ptr[IF_DBL_SLOT], NULL, alloc);
        if (r <= 0) return r;
        if_ptrcache *root = ptrblock(f, f->ptr[IF_DBL_SLOT], 0);
        if (root == NULL) return -1;
        r = ensure_ptrblock(f, &root->ptr[idx / IF_PTRS_PER_BLOCK], root, alloc);
        if (r <= 0) return r;
        owner = ptrblock(f, root->ptr[idx / IF_PTRS_PER_BLOCK], 0);
        if (owner == NULL) return -1;
        slot = &owner->ptr[idx % IF_PTRS_PER_BLOCK];
    }

    if (*slot == 0 && alloc) {
        uint32_t b;
        if (alloc_block(f, &b) != 0) return -1;
        *slot = b;
        if (owner != NULL) owner->dirty = 1;
        else f->inode_dirty = 1;
        *fresh = 1;
    }
    *out = *slot;
    return 0;
}

/* ---- inode ------------------------------------------------------------ */

static int write_inode(ifile *f) {
    unsigned char raw[IF_BLOCK_SIZE];
    memset(raw, 0, sizeof raw);
    put_u32(raw, IF_MAGIC);
    put_u32(raw + 4, IF_VERSION);
    put_u64(raw + 8, f->length);
    put_u32(raw + 16, f->nblocks);
    for (int i = 0; i < IF_INODE_PTRS; i++) put_u32(raw + IF_PTR_OFFSET + 4 * i, f->ptr[i]);
    put_u32(raw + IF_CRC_OFFSET, crc32(raw, IF_CRC_OFFSET));
    return pwrite_full(f->fd, raw, sizeof raw, 0);
}

static void reset(ifile *f, int fd) {
    memset(f, 0, sizeof *f);
    f->fd = fd;
}

int ifile_create(ifile *f, const char *path) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    reset(f, fd);
    f->nblocks = 1; /* the inode */
    if (ifile_commit(f) != 0) {
        int saved = errno;
        close(fd);
        f->fd = -1;
        errno = saved;
        return -1;
    }
    return 0;
}

/* Clears pointers to blocks the committed inode never allocated (see ifile.h). */
static int scrub_block(ifile *f, uint32_t blockno, int depth) {
    if_ptrcache *c = ptrblock(f, blockno, 0);
    if (c == NULL) return -1;
    uint32_t children[IF_PTRS_PER_BLOCK];
    for (int i = 0; i < IF_PTRS_PER_BLOCK; i++) {
        if (c->ptr[i] >= f->nblocks) {
            c->ptr[i] = 0;
            c->dirty = 1;
            f->scrubbed++;
        }
        children[i] = c->ptr[i];
    }
    if (depth > 0) {
        for (int i = 0; i < IF_PTRS_PER_BLOCK; i++) {
            if (children[i] != 0 && scrub_block(f, children[i], depth - 1) != 0) return -1;
        }
    }
    return 0;
}

int ifile_open(ifile *f, const char *path) {
    int fd = open(path, O_RDWR);
    if (fd < 0) return -1;
    reset(f, fd);

    unsigned char raw[IF_BLOCK_SIZE];
    ssize_t n = pread_full(fd, raw, sizeof raw, 0);
    if (n != (ssize_t) sizeof raw || get_u32(raw) != IF_MAGIC || get_u32(raw + 4) != IF_VERSION ||
        get_u32(raw + IF_CRC_OFFSET) != crc32(raw, IF_CRC_OFFSET)) {
        close(fd);
        f->fd = -1;
        errno = n < 0 ? errno : EINVAL;
        return -1;
    }
    f->length = f->committed_length = get_u64(raw + 8);
    f->nblocks = get_u32(raw + 16);
    for (int i = 0; i < IF_INODE_PTRS; i++) {
        f->ptr[i] = get_u32(raw + IF_PTR_OFFSET + 4 * i);
        if (f->ptr[i] >= f->nblocks) { /* can't happen with a valid CRC, but cheap to refuse */
            f->ptr[i] = 0;
            f->scrubbed++;
        }
    }
    if (f->length > IF_MAX_LENGTH || f->nblocks == 0) {
        close(fd);
        f->fd = -1;
        errno = EINVAL;
        return -1;
    }
    if ((f->ptr[IF_INDIRECT_SLOT] && scrub_block(f, f->ptr[IF_INDIRECT_SLOT], 0) != 0) ||
        (f->ptr[IF_DBL_SLOT] && scrub_block(f, f->ptr[IF_DBL_SLOT], 1) != 0)) {
        int saved = errno;
        close(fd);
        f->fd = -1;
        errno = saved;
        return -1;
    }
    return 0;
}

/* ---- data ------------------------------------------------------------- */

ssize_t ifile_write_at(ifile *f, const void *buf, size_t len, uint64_t off) {
    if (off > IF_MAX_LENGTH || len > IF_MAX_LENGTH - off) {
        errno = EFBIG;
        return -1;
    }
    const unsigned char *src = buf;
    size_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint64_t idx = pos / IF_BLOCK_SIZE;
        size_t inner = (size_t) (pos % IF_BLOCK_SIZE);
        size_t chunk = IF_BLOCK_SIZE - inner;
        if (chunk > len - done) chunk = len - done;

        uint32_t blockno;
        int fresh;
        if (map_block(f, idx, 1, &blockno, &fresh) != 0) return -1;
        if (fresh && chunk < IF_BLOCK_SIZE) {
            /* A new block may land on bytes left by an uncommitted write before
             * a crash, so fill all of it: zeros around the new data. */
            unsigned char whole[IF_BLOCK_SIZE];
            memset(whole, 0, sizeof whole);
            memcpy(whole + inner, src + done, chunk);
            if (pwrite_full(f->fd, whole, sizeof whole, block_off(blockno)) != 0) return -1;
        } else if (pwrite_full(f->fd, src + done, chunk, block_off(blockno) + (off_t) inner) != 0) {
            return -1;
        }
        done += chunk;
    }
    if (off + len > f->length) {
        f->length = off + len;
    }
    return (ssize_t) len;
}

ssize_t ifile_read_at(ifile *f, void *buf, size_t len, uint64_t off) {
    if (off >= f->length) return 0;
    if (len > f->length - off) len = (size_t) (f->length - off);
    unsigned char *dst = buf;
    size_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        size_t inner = (size_t) (pos % IF_BLOCK_SIZE);
        size_t chunk = IF_BLOCK_SIZE - inner;
        if (chunk > len - done) chunk = len - done;

        uint32_t blockno;
        int fresh;
        if (map_block(f, pos / IF_BLOCK_SIZE, 0, &blockno, &fresh) != 0) return -1;
        if (blockno == 0) {
            memset(dst + done, 0, chunk); /* hole */
        } else {
            ssize_t n = pread_full(f->fd, dst + done, chunk, block_off(blockno) + (off_t) inner);
            if (n < 0) return -1;
            if ((size_t) n < chunk) {
                errno = EIO; /* a mapped block past the end of the host file */
                return -1;
            }
        }
        done += chunk;
    }
    return (ssize_t) len;
}

int ifile_commit(ifile *f) {
    /* Data and pointer blocks reach the disk before the inode that makes them reachable. */
    if (flush_ptrcache(f) != 0 || fsync(f->fd) != 0) return -1;
    if (write_inode(f) != 0 || fsync(f->fd) != 0) return -1;
    f->committed_length = f->length;
    f->inode_dirty = 0;
    return 0;
}

uint64_t ifile_length(const ifile *f) {
    return f->length;
}

int ifile_close(ifile *f) {
    if (f->fd < 0) return 0;
    int rc = close(f->fd);
    f->fd = -1;
    return rc;
}
