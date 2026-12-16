#include "reader.h"

#include <string.h>

void net_reader_init(net_reader *r) {
    r->start = r->end = 0;
    r->err = 0;
    r->frames = 0;
}

uint8_t *net_reader_space(net_reader *r, size_t *avail) {
    if (r->start == r->end) {
        r->start = r->end = 0;
    } else if (r->start > 0) {
        /* After a drain only a partial frame (< NET_MAX_FRAME bytes) is left, so this copy is small. */
        memmove(r->buf, r->buf + r->start, r->end - r->start);
        r->end -= r->start;
        r->start = 0;
    }
    *avail = NET_RBUF_SIZE - r->end;
    return r->buf + r->end;
}

void net_reader_commit(net_reader *r, size_t n) {
    if (n > NET_RBUF_SIZE - r->end) n = NET_RBUF_SIZE - r->end; /* caller bug; never run past the buffer */
    r->end += n;
}

net_result net_reader_next(net_reader *r, net_msg *out) {
    if (r->err) return (net_result) r->err;
    size_t used = 0;
    const net_result res = net_parse_frame(r->buf + r->start, r->end - r->start, &used, out);
    if (res == NET_MSG) {
        r->start += used;
        r->frames++;
    } else if (res < 0) {
        r->err = res;
    }
    return res;
}
