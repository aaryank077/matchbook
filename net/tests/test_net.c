/*
 * Order-entry protocol tests. The hex fixtures were produced independently
 * with Python's struct module (not by this encoder) and are the same ones
 * shown in net/PROTOCOL.md.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "proto.h"
#include "reader.h"
#include "test.h"

int tests_run, tests_failed, checks_failed;

typedef struct fixture {
    const char *name;
    const char *hex;
} fixture;

static const fixture FIXTURES[] = {
    {"login", "00 1d 4c 54 52 41 44 45 52 30 31 73 33 63 72 65 74 70 61 73 73 77 6f 72 64 21 21 00 00 00 01"},
    {"login_ack", "00 0a 41 00 00 00 00 01 00 00 00 01"},
    {"new_order", "00 23 4f 00 00 00 01 00 00 00 00 00 00 00 2a 42 41 41 50 4c 20 20 20 20 00 00 00 64 00 00 00 00 00 16 ed 24 44"},
    {"cancel", "00 0d 58 00 00 00 02 00 00 00 00 00 00 00 2a"},
    {"replace", "00 21 52 00 00 00 03 00 00 00 00 00 00 00 2a 00 00 00 00 00 00 00 2b 00 00 00 32 00 00 00 00 00 16 eb 30"},
    {"order_ack", "00 1d 4b 00 00 00 01 00 00 00 00 00 00 00 2a 00 00 00 00 00 00 03 e9 00 00 1f 1a ce d9 f0 00"},
    {"reject", "00 0e 4a 00 00 00 02 00 00 00 00 00 00 00 07 0a"},
    {"fill", "00 25 46 00 00 00 03 00 00 00 00 00 00 00 2a 00 00 00 28 00 00 00 00 00 16 ed 24 00 00 00 3c 00 00 00 00 00 00 23 29"},
    {"cancel_ack", "00 0d 43 00 00 00 04 00 00 00 00 00 00 00 2a"},
    {"heartbeat", "00 01 48"},
    {"logout", "00 02 51 00"},
};
#define NFIX (sizeof FIXTURES / sizeof FIXTURES[0])

static size_t unhex(const char *s, uint8_t *out) {
    size_t n = 0;
    unsigned v = 0;
    int half = 0;
    for (; *s; s++) {
        int d = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 : -1;
        if (d < 0) continue;
        v = v << 4 | (unsigned) d;
        if (++half == 2) {
            out[n++] = (uint8_t) v;
            v = 0;
            half = 0;
        }
    }
    return n;
}

/* The messages the fixtures encode, built field by field. */
static net_msg fixture_msg(size_t i) {
    net_msg m;
    memset(&m, 0, sizeof m);
    switch (i) {
        case 0:
            m.type = NET_LOGIN;
            memcpy(m.u.login.session_id, "TRADER01", 8);
            memcpy(m.u.login.secret, "s3cretpassword!!", 16);
            m.u.login.next_expected_server_seq = 1;
            break;
        case 1:
            m.type = NET_LOGIN_ACK;
            m.u.login_ack = (net_login_ack){NET_LOGIN_OK, 1, 1};
            break;
        case 2:
            m.type = NET_NEW_ORDER;
            m.u.new_order.seq = 1;
            m.u.new_order.cl_ord_id = 42;
            m.u.new_order.side = NET_SIDE_BUY;
            memcpy(m.u.new_order.symbol, "AAPL    ", 8);
            m.u.new_order.qty = 100;
            m.u.new_order.price = 1502500; /* $150.25 */
            m.u.new_order.tif = NET_TIF_DAY;
            break;
        case 3:
            m.type = NET_CANCEL;
            m.u.cancel = (net_cancel){2, 42};
            break;
        case 4:
            m.type = NET_REPLACE;
            m.u.replace = (net_replace){3, 42, 43, 50, 1502000};
            break;
        case 5:
            m.type = NET_ORDER_ACK;
            m.u.order_ack = (net_order_ack){1, 42, 1001, 34200000000000ULL}; /* 09:30:00 */
            break;
        case 6:
            m.type = NET_REJECT;
            m.u.reject = (net_reject){2, 7, NET_REJ_DUP_ID};
            break;
        case 7:
            m.type = NET_FILL;
            m.u.fill = (net_fill){3, 42, 40, 1502500, 60, 9001};
            break;
        case 8:
            m.type = NET_CANCEL_ACK;
            m.u.cancel_ack = (net_cancel_ack){4, 42};
            break;
        case 9: m.type = NET_HEARTBEAT; break;
        default:
            m.type = NET_LOGOUT;
            m.u.logout.reason = NET_LOGOUT_USER;
            break;
    }
    return m;
}

/* All fixtures back to back. */
static size_t fixture_stream(uint8_t *out) {
    size_t n = 0;
    for (size_t i = 0; i < NFIX; i++) n += unhex(FIXTURES[i].hex, out + n);
    return n;
}

/* ---- codec --------------------------------------------------------------- */

static void test_encode_matches_fixtures(void) {
    for (size_t i = 0; i < NFIX; i++) {
        uint8_t want[NET_MAX_FRAME], got[NET_MAX_FRAME];
        const size_t wn = unhex(FIXTURES[i].hex, want);
        const net_msg m = fixture_msg(i);
        const size_t gn = net_encode(&m, got, sizeof got);
        CHECK_EQ(gn, wn);
        CHECK(gn == wn && memcmp(got, want, wn) == 0);
        CHECK_EQ(gn, (size_t) (NET_LEN_FIELD + 1 + net_body_size(m.type)));
    }
}

static void test_decode_fixtures(void) {
    for (size_t i = 0; i < NFIX; i++) {
        uint8_t buf[NET_MAX_FRAME], again[NET_MAX_FRAME];
        const size_t n = unhex(FIXTURES[i].hex, buf);
        net_msg m;
        size_t used = 0;
        CHECK_EQ(net_parse_frame(buf, n, &used, &m), NET_MSG);
        CHECK_EQ(used, n);
        CHECK_EQ(m.type, fixture_msg(i).type);
        /* decode then encode gives back the exact bytes */
        CHECK(net_encode(&m, again, sizeof again) == n && memcmp(again, buf, n) == 0);
    }
    /* spot-check fields, including the signed price and the 64-bit timestamp */
    uint8_t buf[NET_MAX_FRAME];
    net_msg m;
    size_t used;
    net_parse_frame(buf, unhex(FIXTURES[2].hex, buf), &used, &m);
    CHECK_EQ(m.u.new_order.seq, 1u);
    CHECK_EQ(m.u.new_order.cl_ord_id, 42u);
    CHECK_EQ(m.u.new_order.side, 'B');
    CHECK(memcmp(m.u.new_order.symbol, "AAPL    ", 8) == 0);
    CHECK_EQ(m.u.new_order.qty, 100u);
    CHECK_EQ(m.u.new_order.price, 1502500);
    CHECK_EQ(m.u.new_order.tif, 'D');
    net_parse_frame(buf, unhex(FIXTURES[5].hex, buf), &used, &m);
    CHECK_EQ(m.u.order_ack.ts_ns, 34200000000000ULL);
    CHECK_EQ(m.u.order_ack.order_id, 1001u);
    net_parse_frame(buf, unhex(FIXTURES[7].hex, buf), &used, &m);
    CHECK_EQ(m.u.fill.leaves_qty, 60u);
    CHECK_EQ(m.u.fill.match_id, 9001u);
}

static void test_negative_price_roundtrips(void) {
    net_msg m = fixture_msg(2), back;
    m.u.new_order.price = -1;
    uint8_t buf[NET_MAX_FRAME];
    size_t used, n = net_encode(&m, buf, sizeof buf);
    CHECK_EQ(net_parse_frame(buf, n, &used, &back), NET_MSG);
    CHECK_EQ(back.u.new_order.price, -1);
    CHECK_EQ(net_validate(&back), NET_REJ_BAD_PRICE);
}

static void test_encode_refuses_unknown_type_and_short_buffer(void) {
    net_msg m = fixture_msg(2);
    uint8_t buf[NET_MAX_FRAME];
    CHECK_EQ(net_encode(&m, buf, 36), 0u); /* needs 37 */
    CHECK_EQ(net_encode(&m, buf, 37), 37u);
    m.type = 'Z';
    CHECK_EQ(net_encode(&m, buf, sizeof buf), 0u);
}

static void test_sequenced_types(void) {
    for (size_t i = 0; i < NFIX; i++) {
        const net_msg m = fixture_msg(i);
        const int seq = net_is_sequenced(m.type);
        const int want = !(m.type == NET_LOGIN || m.type == NET_LOGIN_ACK || m.type == NET_HEARTBEAT ||
                           m.type == NET_LOGOUT);
        CHECK_EQ(seq, want);
        if (!seq) CHECK_EQ(net_msg_seq(&m), 0u);
    }
    net_msg m = fixture_msg(7);
    CHECK_EQ(net_msg_seq(&m), 3u);
}

/* ---- framing errors -------------------------------------------------------- */

static net_result parse_bytes(const uint8_t *b, size_t n) {
    net_msg m;
    size_t used;
    return net_parse_frame(b, n, &used, &m);
}

static void test_partial_header_needs_more(void) {
    const uint8_t one[] = {0x00};
    CHECK_EQ(parse_bytes(one, 0), NET_NEED_MORE);
    CHECK_EQ(parse_bytes(one, 1), NET_NEED_MORE);
    const uint8_t two[] = {0x00, 0x23}; /* a valid length, type not here yet */
    CHECK_EQ(parse_bytes(two, 2), NET_NEED_MORE);
    uint8_t buf[NET_MAX_FRAME];
    const size_t n = unhex(FIXTURES[2].hex, buf);
    for (size_t k = 0; k < n; k++) CHECK_EQ(parse_bytes(buf, k), NET_NEED_MORE);
    CHECK_EQ(parse_bytes(buf, n), NET_MSG);
}

static void test_errors_reported_without_waiting_for_body(void) {
    const uint8_t zero[] = {0x00, 0x00};
    CHECK_EQ(parse_bytes(zero, 2), NET_E_LEN_ZERO);
    const uint8_t too_long[] = {0x01, 0xff}; /* 511 */
    CHECK_EQ(parse_bytes(too_long, 2), NET_E_LEN_MAX);
    const uint8_t huge[] = {0xff, 0xff};
    CHECK_EQ(parse_bytes(huge, 2), NET_E_LEN_MAX);
    const uint8_t max_len_bad_body[] = {0x01, 0xfe, 'O'}; /* 510 is legal, but not for 'O' */
    CHECK_EQ(parse_bytes(max_len_bad_body, 3), NET_E_BODY_LEN);
    const uint8_t bad_type[] = {0x00, 0x0d, 'Z'};
    CHECK_EQ(parse_bytes(bad_type, 3), NET_E_TYPE);
    const uint8_t lower_case[] = {0x00, 0x23, 'o'};
    CHECK_EQ(parse_bytes(lower_case, 3), NET_E_TYPE);
    const uint8_t short_order[] = {0x00, 0x05, 'O'};
    CHECK_EQ(parse_bytes(short_order, 3), NET_E_BODY_LEN);
    const uint8_t long_heartbeat[] = {0x00, 0x02, 'H'};
    CHECK_EQ(parse_bytes(long_heartbeat, 3), NET_E_BODY_LEN);
}

static void test_reader_error_is_sticky(void) {
    static net_reader r;
    net_reader_init(&r);
    uint8_t stream[64];
    size_t n = unhex(FIXTURES[9].hex, stream); /* heartbeat */
    stream[n++] = 0x00;
    stream[n++] = 0x00; /* length 0 */
    n += unhex(FIXTURES[9].hex, stream + n);
    size_t avail;
    memcpy(net_reader_space(&r, &avail), stream, n);
    net_reader_commit(&r, n);
    net_msg m;
    CHECK_EQ(net_reader_next(&r, &m), NET_MSG);
    CHECK_EQ(net_reader_next(&r, &m), NET_E_LEN_ZERO);
    CHECK_EQ(net_reader_next(&r, &m), NET_E_LEN_ZERO); /* the heartbeat after it is never parsed */
    CHECK_EQ(r.frames, 1u);
}

/* ---- chunking ------------------------------------------------------------------ */

/* Feeds stream through a reader in chunks of the given sizes (cycled) and re-encodes every message into out. */
static size_t feed_chunked(const uint8_t *stream, size_t n, const size_t *chunks, size_t nchunks, uint8_t *out,
                           size_t *frames, net_result *last) {
    static net_reader r;
    net_reader_init(&r);
    size_t pos = 0, outn = 0, c = 0;
    net_msg m;
    *frames = 0;
    *last = NET_NEED_MORE;
    while (pos < n) {
        size_t avail;
        uint8_t *dst = net_reader_space(&r, &avail);
        size_t take = chunks[c++ % nchunks];
        if (take > avail) take = avail;
        if (take > n - pos) take = n - pos;
        memcpy(dst, stream + pos, take);
        net_reader_commit(&r, take);
        pos += take;
        net_result res;
        while ((res = net_reader_next(&r, &m)) == NET_MSG) {
            outn += net_encode(&m, out + outn, NET_MAX_FRAME);
            (*frames)++;
        }
        *last = res;
        if (res < 0) break;
    }
    return outn;
}

static void test_every_split_point(void) {
    uint8_t stream[1024], out[1024];
    const size_t n = fixture_stream(stream);
    for (size_t split = 0; split <= n; split++) {
        const size_t chunks[] = {split, n};
        size_t frames;
        net_result last;
        const size_t outn = feed_chunked(stream, n, chunks, 2, out, &frames, &last);
        CHECK_EQ(frames, NFIX);
        CHECK(outn == n && memcmp(out, stream, n) == 0);
        CHECK_EQ(last, NET_NEED_MORE);
    }
}

static void test_one_byte_reads(void) {
    uint8_t stream[1024], out[1024];
    const size_t n = fixture_stream(stream);
    const size_t one[] = {1};
    size_t frames;
    net_result last;
    const size_t outn = feed_chunked(stream, n, one, 1, out, &frames, &last);
    CHECK_EQ(frames, NFIX);
    CHECK(outn == n && memcmp(out, stream, n) == 0);
}

static void test_long_stream_wraps_buffer(void) {
    /* ~270 KB, four times the reader's buffer, in odd-sized reads, so partial frames get moved to the front. */
    enum { REPS = 2000 };
    static uint8_t stream[REPS * 300], out[REPS * 300];
    uint8_t one[1024];
    const size_t n1 = fixture_stream(one);
    for (size_t i = 0; i < REPS; i++) memcpy(stream + i * n1, one, n1);
    const size_t n = REPS * n1;
    const size_t chunks[] = {4093, 1, 517, 65536, 2, 777};
    size_t frames;
    net_result last;
    const size_t outn = feed_chunked(stream, n, chunks, 6, out, &frames, &last);
    CHECK_EQ(frames, (size_t) REPS * NFIX);
    CHECK(outn == n && memcmp(out, stream, n) == 0);
}

static void test_space_is_zero_until_drained(void) {
    static net_reader r;
    net_reader_init(&r);
    size_t avail;
    uint8_t *dst = net_reader_space(&r, &avail);
    CHECK_EQ(avail, (size_t) NET_RBUF_SIZE);
    for (size_t i = 0; i + 3 <= avail; i += 3) memcpy(dst + i, "\x00\x01H", 3); /* heartbeats */
    net_reader_commit(&r, avail - avail % 3);
    net_reader_commit(&r, 1000); /* a caller bug, clamped */
    CHECK_EQ(r.end, (size_t) NET_RBUF_SIZE);
    net_reader_space(&r, &avail);
    CHECK_EQ(avail, 0u);
    net_msg m;
    size_t frames = 0;
    while (net_reader_next(&r, &m) == NET_MSG) frames++;
    CHECK_EQ(frames, (size_t) NET_RBUF_SIZE / 3);
    net_reader_space(&r, &avail);
    CHECK(avail >= NET_RBUF_SIZE - NET_MAX_FRAME);
}

/* ---- validation -------------------------------------------------------------------- */

static void test_validate_new_order(void) {
    net_msg m = fixture_msg(2);
    CHECK_EQ(net_validate(&m), 0);
    m.u.new_order.side = 'Z';
    CHECK_EQ(net_validate(&m), NET_REJ_PROTO);
    m = fixture_msg(2);
    m.u.new_order.tif = 'G';
    CHECK_EQ(net_validate(&m), NET_REJ_PROTO);
    m.u.new_order.tif = NET_TIF_IOC;
    CHECK_EQ(net_validate(&m), 0);

    static const struct {
        const char *sym;
        int ok;
    } syms[] = {{"AAPL    ", 1}, {"BRK.B   ", 1}, {"ABCDEFGH", 1}, {"A       ", 1}, {"        ", 0},
                {" AAPL   ", 0}, {"AA PL   ", 0}, {"aapl    ", 0}, {"AAPL\0   ", 0}, {"AAPL   X", 0}};
    for (size_t i = 0; i < sizeof syms / sizeof syms[0]; i++) {
        m = fixture_msg(2);
        memcpy(m.u.new_order.symbol, syms[i].sym, 8);
        CHECK_EQ(net_validate(&m), syms[i].ok ? 0 : NET_REJ_BAD_SYMBOL);
    }

    m = fixture_msg(2);
    m.u.new_order.qty = 0;
    CHECK_EQ(net_validate(&m), NET_REJ_BAD_QTY);
    m = fixture_msg(2);
    m.u.new_order.price = 0;
    CHECK_EQ(net_validate(&m), NET_REJ_BAD_PRICE);
    m.u.new_order.price = INT64_MIN;
    CHECK_EQ(net_validate(&m), NET_REJ_BAD_PRICE);
}

static void test_validate_replace_and_others(void) {
    net_msg m = fixture_msg(4);
    CHECK_EQ(net_validate(&m), 0);
    m.u.replace.qty = 0;
    CHECK_EQ(net_validate(&m), NET_REJ_BAD_QTY);
    m = fixture_msg(4);
    m.u.replace.price = -5;
    CHECK_EQ(net_validate(&m), NET_REJ_BAD_PRICE);
    m = fixture_msg(4);
    m.u.replace.new_cl_ord_id = m.u.replace.cl_ord_id;
    CHECK_EQ(net_validate(&m), NET_REJ_DUP_ID);
    for (size_t i = 0; i < NFIX; i++) {
        m = fixture_msg(i);
        CHECK_EQ(net_validate(&m), 0);
    }
}

static void test_names(void) {
    CHECK(strcmp(net_reject_str(NET_REJ_DUP_ID), "DUP_ID") == 0);
    CHECK(strcmp(net_reject_str(0), "?") == 0);
    CHECK(strcmp(net_result_str(NET_E_BODY_LEN), "BODY_LEN") == 0);
}

int main(void) {
    RUN(test_encode_matches_fixtures);
    RUN(test_decode_fixtures);
    RUN(test_negative_price_roundtrips);
    RUN(test_encode_refuses_unknown_type_and_short_buffer);
    RUN(test_sequenced_types);
    RUN(test_partial_header_needs_more);
    RUN(test_errors_reported_without_waiting_for_body);
    RUN(test_reader_error_is_sticky);
    RUN(test_every_split_point);
    RUN(test_one_byte_reads);
    RUN(test_long_stream_wraps_buffer);
    RUN(test_space_is_zero_until_drained);
    RUN(test_validate_new_order);
    RUN(test_validate_replace_and_others);
    RUN(test_names);
    printf("%d tests, %d failed\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
}
