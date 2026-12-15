/*
 * Indexed file: a growable file of 4 KB blocks addressed through an inode,
 * the design of the Pintos file system's indexed inode (CMSC 23000 project 4)
 * on top of an ordinary host file.
 *
 * Block 0 is the inode. It holds the file's committed length and 1017 block
 * pointers: 1015 direct, one indirect (a block of 1024 pointers) and one
 * doubly indirect (a block of 1024 pointers to pointer blocks), so a file can
 * reach (1015 + 1024 + 1024^2) * 4 KB, about 4.3 GB. A data block can sit
 * anywhere in the host file; blocks are allocated as writes reach them.
 *
 *   - Growth: writing past the end allocates data blocks, and any pointer
 *     blocks on the way, as needed. Partly written new blocks are zero-filled.
 *   - Holes: pointer 0 means "never written" (block 0 is the inode, so it can't
 *     be a data block). Holes read back as zeros and take no space.
 *   - Length after data: writes change only the in-memory length. ifile_commit
 *     fsyncs every data and pointer block first, then writes the inode with the
 *     new length and fsyncs again. A crash at any point leaves the previously
 *     committed length, so no reader ever sees bytes that weren't durable.
 *   - Stale pointers: a crash after a pointer block was updated but before the
 *     inode was committed can leave pointers to blocks the inode never
 *     allocated. ifile_open scrubs them, or a later allocation could reuse
 *     that block number while a stale pointer still aimed at it.
 *
 * Not thread-safe; one ifile per thread.
 */
#ifndef MB_IFILE_H
#define MB_IFILE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IF_BLOCK_SIZE 4096
#define IF_PTRS_PER_BLOCK (IF_BLOCK_SIZE / 4)
#define IF_INODE_PTRS 1017 /* (4096 - 24 header - 4 crc) / 4 */
#define IF_DIRECT (IF_INODE_PTRS - 2)
#define IF_INDIRECT_SLOT IF_DIRECT
#define IF_DBL_SLOT (IF_DIRECT + 1)
#define IF_MAX_BLOCKS ((uint64_t) IF_DIRECT + IF_PTRS_PER_BLOCK + (uint64_t) IF_PTRS_PER_BLOCK * IF_PTRS_PER_BLOCK)
#define IF_MAX_LENGTH (IF_MAX_BLOCKS * IF_BLOCK_SIZE)

typedef struct if_ptrcache {
    uint32_t blockno; /* 0 = empty slot */
    int dirty;
    unsigned lru;
    uint32_t ptr[IF_PTRS_PER_BLOCK];
} if_ptrcache;

typedef struct ifile {
    int fd;
    uint64_t length;           /* in memory; may run ahead of the committed length */
    uint64_t committed_length; /* what the inode on disk says */
    uint32_t nblocks;          /* blocks allocated, including the inode */
    int inode_dirty;
    uint32_t ptr[IF_INODE_PTRS];
    /* Two pointer blocks cached: enough for sequential access through the
     * doubly indirect tree (one top-level block, one leaf). */
    if_ptrcache pc[2];
    unsigned tick;
    uint64_t scrubbed; /* stale pointers cleared by ifile_open */
} ifile;

/* Creates (or truncates) `path` as an empty indexed file and commits it. 0 on success, -1 with errno set. */
int ifile_create(ifile *f, const char *path);

/* Opens an existing indexed file. -1 with errno = EINVAL if the inode is missing or fails its checksum. */
int ifile_open(ifile *f, const char *path);

/* Returns bytes written (all of len) or -1. Fails with EFBIG past IF_MAX_LENGTH. */
ssize_t ifile_write_at(ifile *f, const void *buf, size_t len, uint64_t off);

/* Returns bytes read: short only at the end of the file. Holes read as zeros. */
ssize_t ifile_read_at(ifile *f, void *buf, size_t len, uint64_t off);

int ifile_commit(ifile *f);

uint64_t ifile_length(const ifile *f);

/* Closes without committing: uncommitted growth is lost, like a crash. */
int ifile_close(ifile *f);

#ifdef __cplusplus
}
#endif

#endif
