#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <errno.h>
#include <stdio.h>

#include "book.h"
#include "idmap.h"
#include "ifile.h"
#include "journal.h"
#include "list.h"
#include "pool.h"
#include "segcache.h"
#include "snapshot.h"
#include "test.h"
#include "wal.h"

int tests_run, tests_failed, checks_failed;

/* ---- trade capture ---------------------------------------------------- */

#define MAX_TRADES 64
static mb_trade trades[MAX_TRADES];
static int ntrades;

static void capture(void *ctx, const mb_trade *t) {
    (void) ctx;
    if (ntrades < MAX_TRADES) trades[ntrades] = *t;
    ntrades++;
}

static mb_book *fresh_book(void) {
    ntrades = 0;
    return mb_book_create(1000, 100, capture, NULL);
}

/* ---- list / pool / idmap --------------------------------------------- */

typedef struct item { int v; list_elem elem; } item;

static void test_list_fifo_and_remove(void) {
    list l;
    list_init(&l);
    item a = {.v = 1}, b = {.v = 2}, c = {.v = 3};
    CHECK(list_empty(&l));
    list_push_back(&l, &a.elem);
    list_push_back(&l, &b.elem);
    list_push_back(&l, &c.elem);
    list_remove(&b.elem);
    CHECK_EQ(list_entry(list_front(&l), item, elem)->v, 1);
    list_remove(&a.elem);
    CHECK_EQ(list_entry(list_front(&l), item, elem)->v, 3);
    list_remove(&c.elem);
    CHECK(list_empty(&l));
}

static void test_pool_exhaustion_and_reuse(void) {
    pool p;
    CHECK_EQ(pool_init(&p, 24, 3), 0);
    void *a = pool_alloc(&p), *b = pool_alloc(&p), *c = pool_alloc(&p);
    CHECK(a && b && c && a != b && b != c);
    CHECK(pool_alloc(&p) == NULL);
    pool_free(&p, b);
    CHECK_EQ(pool_alloc(&p), b);
    CHECK_EQ(p.in_use, 3u);
    pool_destroy(&p);
}

/* Random inserts/removes checked against a plain array, to exercise backward-shift deletion. */
static void test_idmap_matches_naive_model(void) {
    enum { N = 2000 };
    idmap m;
    CHECK_EQ(idmap_init(&m, N), 0);
    static int present[N + 1];
    memset(present, 0, sizeof present);
    srand(7);
    for (int step = 0; step < 200000; step++) {
        uint64_t k = 1 + (uint64_t) (rand() % N);
        if (rand() % 2) {
            int r = idmap_put(&m, k, (void *) (uintptr_t) k);
            CHECK_EQ(r, present[k]);
            present[k] = 1;
        } else {
            void *v = idmap_remove(&m, k);
            CHECK_EQ(v, present[k] ? (void *) (uintptr_t) k : NULL);
            present[k] = 0;
        }
    }
    size_t count = 0;
    for (uint64_t k = 1; k <= N; k++) {
        CHECK_EQ(idmap_get(&m, k), present[k] ? (void *) (uintptr_t) k : NULL);
        count += (size_t) present[k];
    }
    CHECK_EQ(m.count, count);
    idmap_destroy(&m);
}

/* ---- matching rules --------------------------------------------------- */

static void test_resting_orders_set_best_prices(void) {
    mb_book *b = fresh_book();
    CHECK_EQ(mb_limit(b, 1, MB_BUY, 99, 10), MB_OK);
    CHECK_EQ(mb_limit(b, 2, MB_BUY, 100, 5), MB_OK);
    CHECK_EQ(mb_limit(b, 3, MB_SELL, 102, 7), MB_OK);
    CHECK_EQ(mb_best_bid(b), 100);
    CHECK_EQ(mb_best_ask(b), 102);
    CHECK_EQ(mb_depth(b, MB_BUY, 99), 10u);
    CHECK_EQ(ntrades, 0);
    mb_book_destroy(b);
}

static void test_price_time_priority(void) {
    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_SELL, 101, 5); /* older at 101 */
    mb_limit(b, 2, MB_SELL, 100, 5); /* better price */
    mb_limit(b, 3, MB_SELL, 101, 5); /* newer at 101 */
    mb_limit(b, 10, MB_BUY, 101, 12);
    CHECK_EQ(ntrades, 3);
    CHECK_EQ(trades[0].maker_id, 2u); CHECK_EQ(trades[0].price, 100); CHECK_EQ(trades[0].qty, 5u);
    CHECK_EQ(trades[1].maker_id, 1u); CHECK_EQ(trades[1].price, 101); CHECK_EQ(trades[1].qty, 5u);
    CHECK_EQ(trades[2].maker_id, 3u); CHECK_EQ(trades[2].qty, 2u);
    CHECK_EQ(mb_depth(b, MB_SELL, 101), 3u); /* order 3 partially filled, keeps its place */
    CHECK_EQ(mb_best_bid(b), 0);             /* taker fully filled, nothing rests */
    mb_book_destroy(b);
}

static void test_trades_at_maker_price_and_remainder_rests(void) {
    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_BUY, 105, 4);
    mb_limit(b, 2, MB_SELL, 100, 10); /* crosses at 105, rests 6 at 100 */
    CHECK_EQ(ntrades, 1);
    CHECK_EQ(trades[0].price, 105);
    CHECK_EQ(trades[0].taker_side, MB_SELL);
    CHECK_EQ(mb_best_ask(b), 100);
    CHECK_EQ(mb_depth(b, MB_SELL, 100), 6u);
    CHECK_EQ(mb_best_bid(b), 0);
    mb_book_destroy(b);
}

static void test_limit_does_not_trade_through_its_price(void) {
    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_SELL, 100, 5);
    mb_limit(b, 2, MB_SELL, 103, 5);
    mb_limit(b, 3, MB_BUY, 101, 20);
    CHECK_EQ(ntrades, 1);
    CHECK_EQ(mb_best_bid(b), 101);
    CHECK_EQ(mb_depth(b, MB_BUY, 101), 15u);
    CHECK_EQ(mb_best_ask(b), 103);
    mb_book_destroy(b);
}

static void test_market_sweeps_levels_and_discards_rest(void) {
    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_BUY, 100, 3);
    mb_limit(b, 2, MB_BUY, 98, 3);
    uint32_t filled = 0;
    CHECK_EQ(mb_market(b, 9, MB_SELL, 10, &filled), MB_OK);
    CHECK_EQ(filled, 6u);
    CHECK_EQ(ntrades, 2);
    CHECK_EQ(mb_best_bid(b), 0);
    CHECK_EQ(mb_best_ask(b), 0);
    CHECK_EQ(mb_order_count(b), 0u);
    mb_book_destroy(b);
}

static void test_market_rejects_resting_id(void) {
    mb_book *b = fresh_book();
    CHECK_EQ(mb_limit(b, 1, MB_SELL, 100, 5), MB_OK);
    uint32_t filled = 99;
    CHECK_EQ(mb_market(b, 1, MB_BUY, 3, &filled), MB_REJECT_DUP_ID);
    CHECK_EQ(filled, 99u); /* untouched: nothing traded */
    CHECK_EQ(ntrades, 0);
    CHECK_EQ(mb_depth(b, MB_SELL, 100), 5u);
    mb_book_destroy(b);
}

static void test_cancel_updates_best_and_frees_id(void) {
    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_BUY, 100, 5);
    mb_limit(b, 2, MB_BUY, 97, 5);
    CHECK_EQ(mb_cancel(b, 1), MB_OK);
    CHECK_EQ(mb_best_bid(b), 97);
    CHECK_EQ(mb_cancel(b, 1), MB_REJECT_UNKNOWN_ID);
    CHECK_EQ(mb_limit(b, 1, MB_SELL, 200, 1), MB_OK); /* id reusable once gone */
    CHECK_EQ(mb_order_count(b), 2u);
    mb_book_destroy(b);
}

static void test_filled_orders_cannot_be_cancelled(void) {
    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_SELL, 100, 5);
    mb_limit(b, 2, MB_BUY, 100, 5);
    CHECK_EQ(mb_cancel(b, 1), MB_REJECT_UNKNOWN_ID);
    CHECK_EQ(mb_order_count(b), 0u);
    mb_book_destroy(b);
}

static void test_rejects(void) {
    mb_book *b = fresh_book();
    CHECK_EQ(mb_limit(b, 0, MB_BUY, 100, 1), MB_REJECT_BAD_ID);
    CHECK_EQ(mb_limit(b, 1, MB_BUY, 0, 1), MB_REJECT_BAD_PRICE);
    CHECK_EQ(mb_limit(b, 1, MB_BUY, 1001, 1), MB_REJECT_BAD_PRICE);
    CHECK_EQ(mb_limit(b, 1, MB_BUY, 100, 0), MB_REJECT_BAD_QTY);
    CHECK_EQ(mb_limit(b, 1, MB_BUY, 100, 1), MB_OK);
    CHECK_EQ(mb_limit(b, 1, MB_BUY, 99, 1), MB_REJECT_DUP_ID);
    CHECK_EQ(mb_market(b, 5, MB_BUY, 0, NULL), MB_REJECT_BAD_QTY);
    mb_book_destroy(b);
}

static void test_pool_full_rejects_only_the_remainder(void) {
    ntrades = 0;
    mb_book *b = mb_book_create(1000, 2, capture, NULL);
    CHECK_EQ(mb_limit(b, 1, MB_SELL, 100, 1), MB_OK);
    CHECK_EQ(mb_limit(b, 2, MB_SELL, 101, 1), MB_OK);
    CHECK_EQ(mb_limit(b, 3, MB_SELL, 102, 1), MB_REJECT_FULL);
    /* Crossing order frees a slot by filling order 1, then can rest. */
    CHECK_EQ(mb_limit(b, 4, MB_BUY, 100, 3), MB_OK);
    CHECK_EQ(ntrades, 1);
    CHECK_EQ(mb_depth(b, MB_BUY, 100), 2u);
    mb_book_destroy(b);
}

static void test_price_range_edges(void) {
    mb_book *b = fresh_book();
    CHECK_EQ(mb_limit(b, 1, MB_BUY, 1, 1), MB_OK);
    CHECK_EQ(mb_limit(b, 2, MB_SELL, 1000, 1), MB_OK);
    CHECK_EQ(mb_cancel(b, 1), MB_OK);
    CHECK_EQ(mb_cancel(b, 2), MB_OK);
    CHECK_EQ(mb_best_bid(b), 0);
    CHECK_EQ(mb_best_ask(b), 0);
    mb_book_destroy(b);
}

static void test_reduce_keeps_time_priority(void) {
    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_SELL, 100, 10); /* oldest */
    mb_limit(b, 2, MB_SELL, 100, 5);
    CHECK_EQ(mb_reduce(b, 1, 7), MB_OK);
    CHECK_EQ(mb_depth(b, MB_SELL, 100), 8u);
    CHECK_EQ(mb_order_count(b), 2u);
    CHECK_EQ(ntrades, 0);
    /* Order 1 still fills first, with only its 3 remaining shares. */
    mb_limit(b, 10, MB_BUY, 100, 4);
    CHECK_EQ(ntrades, 2);
    CHECK_EQ(trades[0].maker_id, 1u); CHECK_EQ(trades[0].qty, 3u);
    CHECK_EQ(trades[1].maker_id, 2u); CHECK_EQ(trades[1].qty, 1u);
    mb_book_destroy(b);
}

static void test_reduce_to_zero_removes_and_updates_best(void) {
    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_BUY, 100, 5);
    mb_limit(b, 2, MB_BUY, 98, 5);
    CHECK_EQ(mb_reduce(b, 1, 5), MB_OK);
    CHECK_EQ(mb_best_bid(b), 98);
    CHECK_EQ(mb_order_count(b), 1u);
    CHECK_EQ(mb_reduce(b, 1, 1), MB_REJECT_UNKNOWN_ID);
    CHECK_EQ(mb_limit(b, 1, MB_SELL, 200, 1), MB_OK); /* id reusable once gone */
    mb_book_destroy(b);
}

static void test_reduce_rejects(void) {
    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_SELL, 100, 5);
    CHECK_EQ(mb_reduce(b, 0, 1), MB_REJECT_BAD_ID);
    CHECK_EQ(mb_reduce(b, 1, 0), MB_REJECT_BAD_QTY);
    CHECK_EQ(mb_reduce(b, 9, 1), MB_REJECT_UNKNOWN_ID);
    CHECK_EQ(mb_reduce(b, 1, 6), MB_REJECT_BAD_QTY); /* more than remains */
    CHECK_EQ(mb_depth(b, MB_SELL, 100), 5u);         /* and nothing changed */
    CHECK_EQ(mb_best_ask(b), 100);
    mb_book_destroy(b);
}

static void test_lookup(void) {
    mb_book *b = fresh_book();
    mb_side side = MB_BUY;
    int64_t price = 0;
    uint32_t qty = 0;
    mb_limit(b, 1, MB_SELL, 105, 10);
    CHECK_EQ(mb_lookup(b, 1, &side, &price, &qty), 1);
    CHECK(side == MB_SELL && price == 105 && qty == 10);
    mb_reduce(b, 1, 4);
    CHECK_EQ(mb_lookup(b, 1, NULL, NULL, &qty), 1);
    CHECK_EQ(qty, 6u);
    CHECK_EQ(mb_lookup(b, 2, NULL, NULL, NULL), 0);
    CHECK_EQ(mb_lookup(b, 0, NULL, NULL, NULL), 0);
    mb_cancel(b, 1);
    CHECK_EQ(mb_lookup(b, 1, NULL, NULL, NULL), 0);
    mb_book_destroy(b);
}

/* ---- journal ---------------------------------------------------------- */

static void test_crc32_known_vector(void) {
    CHECK_EQ(crc32("123456789", 9), 0xCBF43926u);
}

static void test_record_roundtrip_and_corruption(void) {
    jr_record in = {JR_LIMIT, MB_SELL, 123456789012ULL, -5, 77}, out;
    unsigned char buf[JR_RECORD_SIZE];
    jr_encode(&in, buf);
    CHECK_EQ(jr_decode(buf, &out), 0);
    CHECK(out.kind == in.kind && out.side == in.side && out.id == in.id && out.price == in.price && out.qty == in.qty);
    buf[10] ^= 0x01; /* flip one bit */
    CHECK_EQ(jr_decode(buf, &out), -1);

    jr_record reduce = {JR_REDUCE, 0, 42, 0, 9};
    jr_encode(&reduce, buf);
    CHECK_EQ(jr_decode(buf, &out), 0);
    CHECK(out.kind == JR_REDUCE && out.id == 42 && out.qty == 9);
}

static size_t replay_count;
static void count_replay(void *ctx, const jr_record *r) {
    (void) ctx;
    (void) r;
    replay_count++;
}

static void test_recovery_truncates_torn_tail(void) {
    char path[] = "/tmp/mb_journal_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    close(fd);

    journal j;
    CHECK_EQ(journal_open(&j, path, 1, NULL, NULL, NULL, NULL), 0);
    for (uint64_t i = 1; i <= 5; i++) {
        jr_record r = {JR_LIMIT, MB_BUY, i, 100, 1};
        CHECK_EQ(journal_append(&j, &r), 0);
    }
    /* Simulate a crash halfway through writing record 6. */
    unsigned char partial[JR_RECORD_SIZE];
    jr_record r6 = {JR_LIMIT, MB_BUY, 6, 100, 1};
    jr_encode(&r6, partial);
    fwrite(partial, 1, 13, j.f);
    fclose(j.f);

    size_t replayed = 0, truncated = 0;
    replay_count = 0;
    CHECK_EQ(journal_open(&j, path, 1, count_replay, NULL, &replayed, &truncated), 0);
    CHECK_EQ(replayed, 5u);
    CHECK_EQ(replay_count, 5u);
    CHECK_EQ(truncated, 13u);

    /* New appends land right after the last good record. */
    CHECK_EQ(journal_append(&j, &r6), 0);
    CHECK_EQ(journal_close(&j), 0);
    CHECK_EQ(journal_open(&j, path, 1, NULL, NULL, &replayed, &truncated), 0);
    CHECK_EQ(replayed, 6u);
    CHECK_EQ(truncated, 0u);
    journal_close(&j);
    unlink(path);
}

static void test_recovery_stops_at_corrupt_record(void) {
    char path[] = "/tmp/mb_journal_XXXXXX";
    int fd = mkstemp(path);
    close(fd);
    journal j;
    journal_open(&j, path, 1, NULL, NULL, NULL, NULL);
    for (uint64_t i = 1; i <= 4; i++) {
        jr_record r = {JR_CANCEL, 0, i, 0, 0};
        journal_append(&j, &r);
    }
    journal_close(&j);

    /* Garble a byte inside record 3: records 3 and 4 must be dropped. */
    FILE *f = fopen(path, "r+b");
    fseek(f, 2 * JR_RECORD_SIZE + 9, SEEK_SET);
    fputc(0xFF, f);
    fclose(f);

    size_t replayed = 0, truncated = 0;
    CHECK_EQ(journal_open(&j, path, 1, NULL, NULL, &replayed, &truncated), 0);
    CHECK_EQ(replayed, 2u);
    CHECK_EQ(truncated, 2u * JR_RECORD_SIZE);
    journal_close(&j);
    unlink(path);
}

/* ---- scratch directories ---------------------------------------------- */

static char *scratch_dir(char *buf) {
    strcpy(buf, "/tmp/mb_test_XXXXXX");
    return mkdtemp(buf);
}

static void remove_tree(const char *dir) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK_EQ(system(cmd), 0);
}

/* ---- indexed file ------------------------------------------------------- */

static void fill_pattern(unsigned char *buf, size_t n, uint64_t off) {
    for (size_t i = 0; i < n; i++) buf[i] = (unsigned char) ((off + i) * 2654435761u >> 13);
}

static int matches_pattern(const unsigned char *buf, size_t n, uint64_t off) {
    for (size_t i = 0; i < n; i++) {
        if (buf[i] != (unsigned char) ((off + i) * 2654435761u >> 13)) return 0;
    }
    return 1;
}

static int all_zero(const unsigned char *buf, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (buf[i] != 0) return 0;
    }
    return 1;
}

static void test_ifile_grows_through_every_pointer_level(void) {
    char dir[64], path[128];
    CHECK(scratch_dir(dir) != NULL);
    snprintf(path, sizeof path, "%s/f", dir);
    static unsigned char buf[3 * IF_BLOCK_SIZE];

    ifile f;
    CHECK_EQ(ifile_create(&f, path), 0);
    /* One write in each region, each straddling a block boundary: direct,
     * direct->indirect, indirect->doubly indirect, and deep in the doubly
     * indirect tree (with holes everywhere in between). */
    const uint64_t offs[] = {100, (uint64_t) IF_DIRECT * IF_BLOCK_SIZE - 7,
                             ((uint64_t) IF_DIRECT + IF_PTRS_PER_BLOCK) * IF_BLOCK_SIZE - 5000,
                             ((uint64_t) IF_DIRECT + IF_PTRS_PER_BLOCK + 3 * IF_PTRS_PER_BLOCK + 17) * IF_BLOCK_SIZE + 9};
    const size_t lens[] = {50, 20, 3 * IF_BLOCK_SIZE, 6000};
    for (int i = 0; i < 4; i++) {
        fill_pattern(buf, lens[i], offs[i]);
        CHECK_EQ(ifile_write_at(&f, buf, lens[i], offs[i]), (ssize_t) lens[i]);
    }
    uint64_t end = offs[3] + lens[3];
    CHECK_EQ(ifile_length(&f), end);
    CHECK_EQ(ifile_commit(&f), 0);
    CHECK_EQ(ifile_close(&f), 0);

    /* About 4 GB long, but only the written blocks and their pointer blocks take space. */
    struct stat st;
    CHECK_EQ(stat(path, &st), 0);
    CHECK(st.st_size < 32 * IF_BLOCK_SIZE);

    CHECK_EQ(ifile_open(&f, path), 0);
    CHECK_EQ(ifile_length(&f), end);
    for (int i = 0; i < 4; i++) {
        memset(buf, 0xAA, lens[i]);
        CHECK_EQ(ifile_read_at(&f, buf, lens[i], offs[i]), (ssize_t) lens[i]);
        CHECK(matches_pattern(buf, lens[i], offs[i]));
    }
    /* Holes read back as zeros: inside a written block, and in never-written ones. */
    CHECK_EQ(ifile_read_at(&f, buf, 100, 0), 100);
    CHECK(all_zero(buf, 100));
    CHECK_EQ(ifile_read_at(&f, buf, 4096, 50 * (uint64_t) IF_BLOCK_SIZE), 4096);
    CHECK(all_zero(buf, 4096));
    /* Reads stop at the end of the file. */
    CHECK_EQ(ifile_read_at(&f, buf, 100, end - 10), 10);
    CHECK_EQ(ifile_read_at(&f, buf, 100, end), 0);
    CHECK_EQ(ifile_close(&f), 0);
    remove_tree(dir);
}

static void test_ifile_uncommitted_growth_is_invisible(void) {
    char dir[64], path[128];
    CHECK(scratch_dir(dir) != NULL);
    snprintf(path, sizeof path, "%s/f", dir);
    unsigned char buf[100];
    fill_pattern(buf, sizeof buf, 0);

    ifile f;
    CHECK_EQ(ifile_create(&f, path), 0);
    CHECK_EQ(ifile_write_at(&f, buf, 40, 0), 40);
    CHECK_EQ(ifile_commit(&f), 0);
    CHECK_EQ(ifile_write_at(&f, buf, 100, 1000000), 100); /* grows, but never committed */
    CHECK_EQ(ifile_length(&f), 1000100u);
    CHECK_EQ(ifile_close(&f), 0); /* "crash" */

    CHECK_EQ(ifile_open(&f, path), 0);
    CHECK_EQ(ifile_length(&f), 40u); /* the length only moves after the data is durable */
    CHECK_EQ(ifile_close(&f), 0);
    remove_tree(dir);
}

static void test_ifile_scrubs_stale_pointers_after_crash(void) {
    char dir[64], path[128];
    CHECK(scratch_dir(dir) != NULL);
    snprintf(path, sizeof path, "%s/f", dir);
    unsigned char buf[IF_BLOCK_SIZE];
    const uint64_t ind = (uint64_t) IF_DIRECT * IF_BLOCK_SIZE;                           /* indirect region */
    const uint64_t dbl = ((uint64_t) IF_DIRECT + IF_PTRS_PER_BLOCK) * IF_BLOCK_SIZE; /* doubly indirect */

    ifile f;
    CHECK_EQ(ifile_create(&f, path), 0);
    fill_pattern(buf, sizeof buf, 0);
    CHECK_EQ(ifile_write_at(&f, buf, 10, ind), 10);                       /* allocates the indirect block */
    CHECK_EQ(ifile_write_at(&f, buf, 10, ind + 8 * IF_BLOCK_SIZE - 10), 10); /* length covers block 7 */
    CHECK_EQ(ifile_commit(&f), 0);
    CHECK_EQ(ifile_close(&f), 0);

    /* Next session: fill indirect slot 3, then touch the doubly indirect tree
     * so the dirty indirect block is evicted from the pointer cache and
     * written out. Then crash before the inode is committed: on disk, slot 3
     * now points at a block the committed inode never allocated. */
    CHECK_EQ(ifile_open(&f, path), 0);
    CHECK_EQ(ifile_write_at(&f, buf, sizeof buf, ind + 3 * IF_BLOCK_SIZE), (ssize_t) sizeof buf);
    CHECK_EQ(ifile_write_at(&f, buf, 1, dbl), 1);
    CHECK_EQ(ifile_close(&f), 0);

    CHECK_EQ(ifile_open(&f, path), 0);
    CHECK(f.scrubbed >= 1);
    CHECK_EQ(ifile_read_at(&f, buf, sizeof buf, ind + 3 * IF_BLOCK_SIZE), (ssize_t) sizeof buf);
    CHECK(all_zero(buf, sizeof buf)); /* a hole again, not someone else's block */
    CHECK_EQ(ifile_close(&f), 0);
    remove_tree(dir);
}

static void test_ifile_rejects_bad_inode(void) {
    char dir[64], path[128];
    CHECK(scratch_dir(dir) != NULL);
    snprintf(path, sizeof path, "%s/f", dir);
    ifile f;
    CHECK_EQ(ifile_create(&f, path), 0);
    CHECK_EQ(ifile_close(&f), 0);
    FILE *fp = fopen(path, "r+b");
    fseek(fp, 9, SEEK_SET); /* inside the length field */
    fputc(0x7F, fp);
    fclose(fp);
    errno = 0;
    CHECK_EQ(ifile_open(&f, path), -1);
    CHECK_EQ(errno, EINVAL);
    remove_tree(dir);
}

/* ---- snapshots --------------------------------------------------------- */

typedef struct order_list {
    size_t n;
    uint64_t id[64];
    int64_t price[64];
    uint32_t qty[64];
    mb_side side[64];
} order_list;

static void collect(void *ctx, uint64_t id, mb_side side, int64_t price, uint32_t qty) {
    order_list *l = ctx;
    if (l->n < 64) {
        l->id[l->n] = id;
        l->side[l->n] = side;
        l->price[l->n] = price;
        l->qty[l->n] = qty;
    }
    l->n++;
}

static int same_orders(const mb_book *a, const mb_book *b) {
    order_list x = {0}, y = {0};
    mb_for_each_order(a, collect, &x);
    mb_for_each_order(b, collect, &y);
    return memcmp(&x, &y, sizeof x) == 0;
}

static void test_snapshot_roundtrip_keeps_time_priority(void) {
    char dir[64], path[128];
    CHECK(scratch_dir(dir) != NULL);
    snprintf(path, sizeof path, "%s/snap", dir);

    mb_book *b = fresh_book();
    mb_limit(b, 1, MB_BUY, 100, 5);
    mb_limit(b, 2, MB_BUY, 100, 7); /* behind 1 at the same price */
    mb_limit(b, 3, MB_BUY, 99, 4);
    mb_limit(b, 4, MB_SELL, 105, 6);
    mb_limit(b, 5, MB_SELL, 105, 2);
    mb_reduce(b, 1, 2);             /* reduced in place: still first in line */
    CHECK_EQ(snapshot_save(b, path, 42), SNAP_OK);

    mb_book *c = fresh_book();
    uint64_t seq = 0;
    CHECK_EQ(snapshot_load(c, path, &seq), SNAP_OK);
    CHECK_EQ(seq, 42u);
    CHECK(same_orders(b, c));
    CHECK_EQ(mb_best_bid(c), 100);
    CHECK_EQ(mb_best_ask(c), 105);
    CHECK_EQ(ntrades, 0); /* loading never trades */

    /* Same fills in the same order from both books. */
    mb_market(c, 10, MB_SELL, 4, NULL);
    CHECK_EQ(ntrades, 2);
    CHECK(trades[0].maker_id == 1 && trades[0].qty == 3);
    CHECK(trades[1].maker_id == 2 && trades[1].qty == 1);

    /* A non-empty book can't load a snapshot. */
    CHECK_EQ(snapshot_load(c, path, NULL), SNAP_MISMATCH);
    mb_book_destroy(b);
    mb_book_destroy(c);
    remove_tree(dir);
}

static void test_snapshot_detects_corruption_and_mismatch(void) {
    char dir[64], path[128];
    CHECK(scratch_dir(dir) != NULL);
    snprintf(path, sizeof path, "%s/snap", dir);
    mb_book *b = fresh_book(); /* max price 1000 */
    mb_limit(b, 1, MB_BUY, 900, 5);
    mb_limit(b, 2, MB_SELL, 950, 5);
    CHECK_EQ(snapshot_save(b, path, 7), SNAP_OK);

    /* A book with a smaller price range can't hold these orders. */
    mb_book *small = mb_book_create(500, 100, NULL, NULL);
    CHECK_EQ(snapshot_load(small, path, NULL), SNAP_MISMATCH);
    mb_book_destroy(small);

    /* Flip a bit in an order's quantity: the payload CRC catches it before
     * anything is loaded. The data block is the second block of the file. */
    FILE *fp = fopen(path, "r+b");
    fseek(fp, IF_BLOCK_SIZE + SNAP_HEADER_SIZE + 16, SEEK_SET);
    int ch = fgetc(fp);
    fseek(fp, IF_BLOCK_SIZE + SNAP_HEADER_SIZE + 16, SEEK_SET);
    fputc(ch ^ 1, fp);
    fclose(fp);
    mb_book *c = fresh_book();
    CHECK_EQ(snapshot_load(c, path, NULL), SNAP_CORRUPT);
    CHECK_EQ(mb_order_count(c), 0u);

    /* A leftover .tmp from a crash mid-save doesn't affect the real file. */
    char tmp[160];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    CHECK_EQ(snapshot_save(b, path, 8), SNAP_OK);
    CHECK_EQ(access(tmp, F_OK), -1);
    uint64_t seq = 0;
    CHECK_EQ(snapshot_load(c, path, &seq), SNAP_OK);
    CHECK_EQ(seq, 8u);
    mb_book_destroy(b);
    mb_book_destroy(c);
    remove_tree(dir);
}

static void test_snapshot_large_book_uses_indirect_blocks(void) {
    char dir[64], path[128];
    CHECK(scratch_dir(dir) != NULL);
    snprintf(path, sizeof path, "%s/snap", dir);
    /* 200k orders x 24 bytes = 4.8 MB, past the 4 MB the direct pointers cover. */
    const size_t n = 200000;
    mb_book *b = mb_book_create(10000, n, NULL, NULL);
    for (size_t i = 0; i < n; i++) {
        mb_side side = i % 2 ? MB_SELL : MB_BUY;
        int64_t price = side == MB_BUY ? 1 + (int64_t) (i % 4999) : 5001 + (int64_t) (i % 4999);
        CHECK_EQ(mb_limit(b, i + 1, side, price, 1 + (uint32_t) (i % 50)), MB_OK);
    }
    CHECK_EQ(snapshot_save(b, path, 1), SNAP_OK);
    mb_book *c = mb_book_create(10000, n, NULL, NULL);
    CHECK_EQ(snapshot_load(c, path, NULL), SNAP_OK);
    CHECK_EQ(mb_order_count(c), n);
    CHECK_EQ(mb_best_bid(c), mb_best_bid(b));
    CHECK_EQ(mb_best_ask(c), mb_best_ask(b));
    for (int64_t p = 1; p <= 10000; p += 37) {
        CHECK_EQ(mb_depth(c, MB_BUY, p), mb_depth(b, MB_BUY, p));
        CHECK_EQ(mb_depth(c, MB_SELL, p), mb_depth(b, MB_SELL, p));
    }
    mb_book_destroy(b);
    mb_book_destroy(c);
    remove_tree(dir);
}

/* ---- clock cache ------------------------------------------------------- */

static int loads;
static ssize_t fake_load(void *ctx, uint64_t seg, uint32_t blk, unsigned char *buf) {
    (void) ctx;
    loads++;
    buf[0] = (unsigned char) seg;
    buf[1] = (unsigned char) blk;
    return 64;
}

static int cached(segcache *c, uint64_t seg, uint32_t blk) {
    for (size_t i = 0; i < c->nframes; i++) {
        if (c->frames[i].in_use && c->frames[i].seg == seg && c->frames[i].blk == blk) return 1;
    }
    return 0;
}

static void test_segcache_second_chance(void) {
    segcache c;
    size_t len;
    CHECK_EQ(sc_init(&c, 3), 0);
    loads = 0;
    const unsigned char *d = sc_get(&c, 1, 0, &len, fake_load, NULL);
    CHECK(d != NULL && d[0] == 1 && len == 64);
    sc_get(&c, 2, 0, &len, fake_load, NULL);
    sc_get(&c, 3, 0, &len, fake_load, NULL);
    CHECK_EQ(loads, 3);
    CHECK_EQ(c.evictions, 0u); /* free frames first */

    sc_get(&c, 1, 0, &len, fake_load, NULL); /* hit: block 1 gets its accessed bit */
    sc_get(&c, 3, 0, &len, fake_load, NULL);
    CHECK_EQ(c.hits, 2u);
    CHECK_EQ(loads, 3);

    /* The hand passes 1 (bit set: cleared, spared) and evicts 2 (never reused). */
    sc_get(&c, 4, 0, &len, fake_load, NULL);
    CHECK(cached(&c, 1, 0) && !cached(&c, 2, 0) && cached(&c, 3, 0) && cached(&c, 4, 0));
    /* 3 had its bit set and was passed over too; now 1's bit is clear, so 1 goes next. */
    sc_get(&c, 5, 0, &len, fake_load, NULL);
    CHECK(!cached(&c, 1, 0) && cached(&c, 3, 0) && cached(&c, 4, 0) && cached(&c, 5, 0));
    CHECK_EQ(c.evictions, 2u);
    CHECK_EQ(c.misses, 5u);

    /* Write-through extends a cached partial block; invalidation drops a segment. */
    unsigned char rec[JR_RECORD_SIZE] = {9};
    sc_write_through(&c, 5, 0, 64, rec, sizeof rec);
    d = sc_get(&c, 5, 0, &len, fake_load, NULL);
    CHECK(len == 64 + JR_RECORD_SIZE && d[64] == 9);
    sc_invalidate(&c, 5, 0);
    CHECK(!cached(&c, 5, 0));
    sc_destroy(&c);
}

/* ---- segmented WAL ----------------------------------------------------- */

static int load_snap(void *ctx, const char *path, uint64_t *seq) {
    return snapshot_load(ctx, path, seq) == SNAP_OK ? 0 : -1;
}
static int save_snap(void *ctx, const char *path, uint64_t seq) {
    return snapshot_save(ctx, path, seq) == SNAP_OK ? 0 : -1;
}
static void replay_into(void *ctx, const jr_record *r) {
    mb_book *b = ctx;
    switch (r->kind) {
        case JR_LIMIT: mb_limit(b, r->id, (mb_side) r->side, r->price, r->qty); break;
        case JR_CANCEL: mb_cancel(b, r->id); break;
        default: break;
    }
}

/* Appends and applies `n` limit orders with ids from `first_id`. */
static void wal_add_orders(wal *w, mb_book *b, uint64_t first_id, int n) {
    for (int i = 0; i < n; i++) {
        uint64_t id = first_id + (uint64_t) i;
        jr_record r = {JR_LIMIT, MB_BUY, id, 1 + (int64_t) (id % 50), 1};
        CHECK_EQ(wal_append(w, &r), 0);
        replay_into(b, &r);
    }
}

static int count_segments(const char *dir) {
    char cmd[256];
    snprintf(cmd, sizeof cmd, "ls '%s' | grep -c '^seg-' > '%s/count'", dir, dir);
    if (system(cmd) == -1) return -1;
    char path[160];
    snprintf(path, sizeof path, "%s/count", dir);
    FILE *f = fopen(path, "r");
    int n = -1;
    if (f != NULL) {
        if (fscanf(f, "%d", &n) != 1) n = -1;
        fclose(f);
    }
    unlink(path);
    return n;
}

static void test_wal_compacts_and_recovers(void) {
    char dir[64];
    CHECK(scratch_dir(dir) != NULL);
    wal_config cfg = {.segment_records = 4, .snapshot_every = 2, .fsync_every = 1, .cache_blocks = 2};

    mb_book *b = fresh_book();
    wal_hooks hooks = {replay_into, load_snap, save_snap, b};
    wal w;
    CHECK_EQ(wal_open(&w, dir, &cfg, &hooks), 0);
    wal_add_orders(&w, b, 1, 19); /* seqs 0..18: compactions at 8 and 16 */
    CHECK_EQ(w.stats.snapshots_written, 2u);
    CHECK_EQ(w.base, 16u);
    CHECK_EQ(count_segments(dir), 1); /* seg-16 holds 16..18 */

    jr_record r;
    CHECK_EQ(wal_read(&w, 15, &r), 1); /* compacted away */
    CHECK_EQ(wal_read(&w, 17, &r), 0);
    CHECK_EQ(r.id, 18u);
    CHECK_EQ(wal_read(&w, 19, &r), 1); /* not written yet */
    CHECK_EQ(wal_close(&w), 0);

    /* Restart: snapshot (orders 1..16) plus the tail (17..19). */
    mb_book *c = fresh_book();
    hooks.ctx = c;
    CHECK_EQ(wal_open(&w, dir, &cfg, &hooks), 0);
    CHECK(w.stats.snapshot_loaded);
    CHECK_EQ(w.stats.snapshot_seq, 16u);
    CHECK_EQ(w.stats.replayed, 3u);
    CHECK(same_orders(b, c));
    CHECK_EQ(w.next, 19u);
    CHECK_EQ(wal_close(&w), 0);
    mb_book_destroy(b);
    mb_book_destroy(c);
    remove_tree(dir);
}

static void test_wal_recovers_from_crash_during_compaction(void) {
    char dir[64], path[160];
    CHECK(scratch_dir(dir) != NULL);
    wal_config cfg = {.segment_records = 4, .snapshot_every = 2, .fsync_every = 1, .cache_blocks = 1};
    mb_book *b = fresh_book();
    wal_hooks hooks = {replay_into, load_snap, save_snap, b};
    wal w;
    CHECK_EQ(wal_open(&w, dir, &cfg, &hooks), 0);
    wal_add_orders(&w, b, 1, 10); /* compaction at 8; seg-8 holds 8, 9 */
    CHECK_EQ(wal_close(&w), 0);

    /* Recreate what a crash between "snapshot written" and "old segments
     * deleted" leaves: a covered segment (records 4..7, garbage is fine since
     * it must not be read), plus a half-written snapshot.mbs.tmp. */
    snprintf(path, sizeof path, "%s/seg-%020d.log", dir, 4);
    FILE *f = fopen(path, "wb");
    for (int i = 0; i < 4 * JR_RECORD_SIZE; i++) fputc(0xEE, f);
    fclose(f);
    snprintf(path, sizeof path, "%s/snapshot.mbs.tmp", dir);
    f = fopen(path, "wb");
    fputs("partial", f);
    fclose(f);

    mb_book *c = fresh_book();
    hooks.ctx = c;
    CHECK_EQ(wal_open(&w, dir, &cfg, &hooks), 0);
    CHECK_EQ(w.stats.covered_segments_removed, 1u);
    CHECK_EQ(w.stats.snapshot_seq, 8u);
    CHECK_EQ(w.stats.replayed, 2u);
    CHECK_EQ(access(path, F_OK), -1);
    CHECK(same_orders(b, c));
    CHECK_EQ(wal_close(&w), 0);

    /* A missing segment is an error, not silently skipped data. */
    snprintf(path, sizeof path, "%s/seg-%020d.log", dir, 12);
    f = fopen(path, "wb");
    fclose(f);
    snprintf(path, sizeof path, "%s/seg-%020d.log", dir, 8);
    CHECK_EQ(unlink(path), 0);
    mb_book *e = fresh_book();
    hooks.ctx = e;
    CHECK_EQ(wal_open(&w, dir, &cfg, &hooks), -1);
    CHECK(strstr(w.err, "missing") != NULL);
    mb_book_destroy(b);
    mb_book_destroy(c);
    mb_book_destroy(e);
    remove_tree(dir);
}

static void test_wal_torn_tail_in_newest_segment(void) {
    char dir[64], path[160];
    CHECK(scratch_dir(dir) != NULL);
    wal_config cfg = {.segment_records = 4, .snapshot_every = 0, .fsync_every = 1, .cache_blocks = 1};
    mb_book *b = fresh_book();
    wal_hooks hooks = {replay_into, load_snap, save_snap, b};
    wal w;
    CHECK_EQ(wal_open(&w, dir, &cfg, &hooks), 0);
    wal_add_orders(&w, b, 1, 7); /* seg-0: 0..3, seg-4: 4..6 */
    CHECK_EQ(wal_close(&w), 0);

    snprintf(path, sizeof path, "%s/seg-%020d.log", dir, 4);
    CHECK_EQ(truncate(path, 2 * JR_RECORD_SIZE + 11), 0); /* record 6 half-written */

    mb_book *c = fresh_book();
    hooks.ctx = c;
    CHECK_EQ(wal_open(&w, dir, &cfg, &hooks), 0);
    CHECK_EQ(w.stats.replayed, 6u);
    CHECK_EQ(w.stats.truncated_bytes, 11u);
    CHECK_EQ(w.next, 6u);
    jr_record r = {JR_LIMIT, MB_BUY, 100, 7, 1};
    CHECK_EQ(wal_append(&w, &r), 0); /* lands as seq 6, right after the last good record */
    CHECK_EQ(wal_read(&w, 6, &r), 0);
    CHECK_EQ(r.id, 100u);
    CHECK_EQ(wal_read(&w, 0, &r), 0); /* no snapshots: everything is still retained */
    CHECK_EQ(r.id, 1u);
    CHECK_EQ(wal_close(&w), 0);
    mb_book_destroy(b);
    mb_book_destroy(c);
    remove_tree(dir);
}

int main(void) {
    RUN(test_list_fifo_and_remove);
    RUN(test_pool_exhaustion_and_reuse);
    RUN(test_idmap_matches_naive_model);
    RUN(test_resting_orders_set_best_prices);
    RUN(test_price_time_priority);
    RUN(test_trades_at_maker_price_and_remainder_rests);
    RUN(test_limit_does_not_trade_through_its_price);
    RUN(test_market_sweeps_levels_and_discards_rest);
    RUN(test_market_rejects_resting_id);
    RUN(test_cancel_updates_best_and_frees_id);
    RUN(test_filled_orders_cannot_be_cancelled);
    RUN(test_rejects);
    RUN(test_pool_full_rejects_only_the_remainder);
    RUN(test_price_range_edges);
    RUN(test_reduce_keeps_time_priority);
    RUN(test_reduce_to_zero_removes_and_updates_best);
    RUN(test_reduce_rejects);
    RUN(test_lookup);
    RUN(test_crc32_known_vector);
    RUN(test_record_roundtrip_and_corruption);
    RUN(test_recovery_truncates_torn_tail);
    RUN(test_recovery_stops_at_corrupt_record);
    RUN(test_ifile_grows_through_every_pointer_level);
    RUN(test_ifile_uncommitted_growth_is_invisible);
    RUN(test_ifile_scrubs_stale_pointers_after_crash);
    RUN(test_ifile_rejects_bad_inode);
    RUN(test_snapshot_roundtrip_keeps_time_priority);
    RUN(test_snapshot_detects_corruption_and_mismatch);
    RUN(test_snapshot_large_book_uses_indirect_blocks);
    RUN(test_segcache_second_chance);
    RUN(test_wal_compacts_and_recovers);
    RUN(test_wal_recovers_from_crash_during_compaction);
    RUN(test_wal_torn_tail_in_newest_segment);

    printf("%d tests, %d failed\n", tests_run, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
