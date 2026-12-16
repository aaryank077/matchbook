/*
 * Incremental frame reader for one connection.
 *
 * The socket layer asks for free space, reads into it, commits what it read,
 * then calls net_reader_next until it returns NET_NEED_MORE. Frames may be
 * split across reads at any byte, and one read may hold many frames; the
 * result is the same message sequence however the bytes were chunked.
 *
 * The buffer is fixed, not grow-only: a frame is at most NET_MAX_FRAME bytes,
 * so once every complete frame has been taken, fewer than NET_MAX_FRAME bytes
 * are left over. net_reader_space slides those few bytes to the front, so
 * after a drain a read always has at least NET_RBUF_SIZE - NET_MAX_FRAME bytes
 * to fill, and nothing is allocated per connection after setup.
 *
 * The first error is sticky: every later call returns it, because the stream
 * can't be resynchronised after a bad length. The session layer sends
 * Reject(PROTO) and closes.
 */
#ifndef MB_NET_READER_H
#define MB_NET_READER_H

#include <stddef.h>
#include <stdint.h>

#include "proto.h"

#define NET_RBUF_SIZE 65536

typedef struct net_reader {
    size_t start; /* first unparsed byte */
    size_t end;   /* one past the last byte read */
    int err;      /* sticky net_result error, or 0 */
    uint64_t frames;
    uint8_t buf[NET_RBUF_SIZE];
} net_reader;

void net_reader_init(net_reader *r);

/*
 * Returns where to read next and sets *avail to how many bytes fit. Drain
 * with net_reader_next first; with frames still waiting, *avail may be 0.
 */
uint8_t *net_reader_space(net_reader *r, size_t *avail);

/* Records that n bytes were written at the pointer net_reader_space returned. */
void net_reader_commit(net_reader *r, size_t n);

/* NET_MSG with *out filled, NET_NEED_MORE, or a (sticky) negative error. */
net_result net_reader_next(net_reader *r, net_msg *out);

/* Bytes received but not yet returned as a frame. */
static inline size_t net_reader_pending(const net_reader *r) {
    return r->end - r->start;
}

#endif
