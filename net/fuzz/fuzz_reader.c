/*
 * Fuzz target for the order-entry parser (libFuzzer entry point; on systems
 * without libFuzzer, net/fuzz/driver.c calls it in a loop).
 *
 * Properties checked on every input:
 *   1. Parsing the whole input at once never reads out of bounds (the
 *      sanitizers check this) and stops at the first error.
 *   2. Every decoded frame re-encodes to exactly the bytes it came from.
 *   3. Feeding the same bytes through net_reader one byte at a time, and in
 *      pseudo-random chunk sizes, yields the same frames and the same final
 *      result as the one-shot parse.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto.h"
#include "reader.h"

#define MAX_INPUT (1u << 20)

#define REQUIRE(cond, ...)                                                                          \
    do {                                                                                            \
        if (!(cond)) {                                                                              \
            fprintf(stderr, "fuzz property failed at %s:%d: %s\n  ", __FILE__, __LINE__, #cond);    \
            fprintf(stderr, __VA_ARGS__);                                                           \
            fprintf(stderr, "\n");                                                                  \
            abort();                                                                                \
        }                                                                                           \
    } while (0)

static uint64_t splitmix(uint64_t *s) {
    uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ULL;
    return h;
}

static uint8_t out[MAX_INPUT + NET_MAX_FRAME];
static net_reader reader;

/* mode 0: one byte per read; otherwise random sizes from seed. */
static void check_chunked(const uint8_t *data, size_t size, size_t ref_consumed, size_t ref_frames,
                          net_result ref_last, int mode, uint64_t seed) {
    net_reader_init(&reader);
    size_t pos = 0, outn = 0, frames = 0;
    net_result last = NET_NEED_MORE;
    net_msg m;
    while (pos < size) {
        size_t avail;
        uint8_t *dst = net_reader_space(&reader, &avail);
        REQUIRE(avail >= NET_RBUF_SIZE - NET_MAX_FRAME, "reader offered only %zu bytes after a drain", avail);
        size_t take = 1;
        if (mode) {
            const uint64_t r = splitmix(&seed);
            /* mostly small reads that split headers and bodies, sometimes big ones */
            take = (r & 3) ? 1 + (size_t) (r >> 8) % 48 : 1 + (size_t) (r >> 8) % 4096;
        }
        if (take > avail) take = avail;
        if (take > size - pos) take = size - pos;
        memcpy(dst, data + pos, take);
        net_reader_commit(&reader, take);
        pos += take;
        while ((last = net_reader_next(&reader, &m)) == NET_MSG) {
            const size_t n = net_encode(&m, out + outn, NET_MAX_FRAME);
            REQUIRE(n > 0, "decoded a message the encoder refuses (type 0x%02x)", m.type);
            outn += n;
            frames++;
        }
        if (last < 0) break;
        REQUIRE(net_reader_pending(&reader) < NET_MAX_FRAME, "%zu bytes pending after a drain",
                net_reader_pending(&reader));
    }
    REQUIRE(frames == ref_frames, "mode %d: %zu frames, one-shot parse had %zu", mode, frames, ref_frames);
    REQUIRE(last == ref_last, "mode %d: ended with %s, one-shot parse with %s", mode, net_result_str(last),
            net_result_str(ref_last));
    REQUIRE(outn == ref_consumed && memcmp(out, data, outn) == 0, "mode %d: frames differ from the input bytes",
            mode);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > MAX_INPUT) return 0;

    /* One-shot reference parse straight off the input buffer. */
    size_t pos = 0, frames = 0;
    net_result last;
    net_msg m;
    for (;;) {
        size_t used = 0;
        last = net_parse_frame(data + pos, size - pos, &used, &m);
        if (last != NET_MSG) break;
        REQUIRE(used >= NET_LEN_FIELD + 1 && used <= NET_MAX_FRAME && used <= size - pos, "bad frame length %zu",
                used);
        uint8_t enc[NET_MAX_FRAME];
        const size_t n = net_encode(&m, enc, sizeof enc);
        REQUIRE(n == used && memcmp(enc, data + pos, n) == 0, "frame at offset %zu doesn't round-trip", pos);
        const uint8_t why = net_validate(&m);
        REQUIRE(why == 0 || net_reject_str(why)[0] != '?', "net_validate returned unknown reason %u", why);
        REQUIRE(net_is_sequenced(m.type) || net_msg_seq(&m) == 0, "unsequenced message has a seq");
        pos += used;
        frames++;
    }
    REQUIRE(last == NET_NEED_MORE || last < 0, "unexpected result %d", (int) last);
    if (last == NET_NEED_MORE) {
        REQUIRE(size - pos < NET_MAX_FRAME, "NEED_MORE with %zu bytes left", size - pos);
    }

    check_chunked(data, size, pos, frames, last, 0, 0);
    check_chunked(data, size, pos, frames, last, 1, fnv1a(data, size));
    return 0;
}
