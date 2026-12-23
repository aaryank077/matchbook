#include <gtest/gtest.h>

#include <memory>
#include <random>

#include "features/features.hpp"
#include "features/model.hpp"
#include "features/options.hpp"
#include "features/predictor.hpp"

using features::order_flow;
using replay::TopOfBook;

namespace {
struct BookFree {
    void operator()(mb_book* b) const { mb_book_destroy(b); }
};
using BookPtr = std::unique_ptr<mb_book, BookFree>;
TopOfBook top(int64_t bid, uint64_t bq, int64_t ask, uint64_t aq) { return {bid, ask, bq, aq}; }
}  // namespace

TEST(OrderFlow, EachTerm) {
    const TopOfBook t = top(100, 50, 102, 70);
    EXPECT_EQ(order_flow(t, t), 0);
    EXPECT_EQ(order_flow(t, top(100, 80, 102, 70)), 30);    // bid grows
    EXPECT_EQ(order_flow(t, top(101, 10, 102, 70)), 10);    // bid improves: all new size counts
    EXPECT_EQ(order_flow(t, top(99, 500, 102, 70)), -50);   // bid drops: the old size left
    EXPECT_EQ(order_flow(t, top(100, 50, 102, 90)), -20);   // ask grows
    EXPECT_EQ(order_flow(t, top(100, 50, 101, 30)), -30);   // ask improves
    EXPECT_EQ(order_flow(t, top(100, 50, 103, 999)), 70);   // ask lifted
}

TEST(OrderFlow, EmptySides) {
    const TopOfBook t = top(100, 50, 102, 70);
    EXPECT_EQ(order_flow(t, top(0, 0, 102, 70)), -50);
    EXPECT_EQ(order_flow(t, top(100, 50, 0, 0)), 70);
    EXPECT_EQ(order_flow(top(100, 50, 0, 0), t), -70);
    EXPECT_EQ(order_flow(TopOfBook{}, t), 50 - 70);
}

TEST(State, ReadyNeedsHistoryAndBothSides) {
    features::State s;
    for (int i = 1; i <= 200; i++) s.update(top(100, 1, 101, 1), 0, i);
    EXPECT_FALSE(s.ready());  // event 0 had no mid
    s.update(top(100, 1, 101, 1), 0, 201);
    EXPECT_TRUE(s.ready());
    s.update(top(0, 0, 101, 1), 0, 202);
    EXPECT_FALSE(s.ready());
}

TEST(State, MidCarriesOverAnEmptySide) {
    BookPtr b(mb_book_create(1000, 16, nullptr, nullptr));
    features::State s;
    for (int i = 1; i <= 300; i++) s.update(top(100, 1, 102, 1), 0, i);
    s.update(top(0, 0, 102, 1), 0, 301);
    s.update(top(100, 1, 102, 1), 0, 302);  // same mid as before the gap: not a move
    s.update(top(100, 1, 104, 1), 0, 303);
    features::Vector x;
    s.compute(b.get(), x);
    EXPECT_EQ(x[10], 1);
    EXPECT_EQ(x[8], 1);  // mid 101 -> 102
}

TEST(State, FiveCentImbalanceStopsAtFiveLevels) {
    BookPtr b(mb_book_create(1000, 64, nullptr, nullptr));
    uint64_t id = 1;
    for (int i = 0; i < 6; i++) {
        ASSERT_EQ(mb_limit(b.get(), id++, MB_BUY, 100 - i, i == 5 ? 1000 : 3), MB_OK);
        ASSERT_EQ(mb_limit(b.get(), id++, MB_SELL, 110 + i, i == 5 ? 5000 : 1), MB_OK);
    }
    features::State s;
    for (int i = 1; i <= 201; i++) s.update(replay::Replayer::top(b.get()), 0, i);
    features::Vector x;
    s.compute(b.get(), x);
    EXPECT_DOUBLE_EQ(x[2], (15.0 - 5.0) / 20.0);
    EXPECT_DOUBLE_EQ(x[1], 0.5);
    EXPECT_DOUBLE_EQ(x[3], 2.5);  // weighted mid 107.5, mid 105
}

// Long enough for the ring to wrap many times.
TEST(State, RunningSumsMatchDirectSums) {
    BookPtr b(mb_book_create(1000, 16, nullptr, nullptr));
    std::mt19937_64 rng(1);
    std::vector<TopOfBook> tops{{}};
    std::vector<int64_t> trades{0};
    features::State s;
    for (uint64_t n = 1; n <= 20000; n++) {
        const int64_t bid = 100 + int64_t(rng() % 3);
        tops.push_back(top(bid, 1 + rng() % 900, bid + 1 + int64_t(rng() % 3), 1 + rng() % 900));
        trades.push_back(int64_t(rng() % 2001) - 1000);
        s.update(tops.back(), trades.back(), n * 1000);
        if (n < 201 || n % 37) continue;
        features::Vector x;
        s.compute(b.get(), x);
        for (auto [w, col] : {std::pair{10, 4}, {50, 5}, {200, 6}}) {
            int64_t flow = 0, depth = 0;
            for (uint64_t i = n - uint64_t(w) + 1; i <= n; i++) {
                flow += order_flow(tops[i - 1], tops[i]);
                depth += int64_t(tops[i].bid_qty + tops[i].ask_qty);
            }
            ASSERT_DOUBLE_EQ(x[size_t(col)], double(flow) / (double(depth) / (2.0 * w))) << n;
        }
        int64_t trade = 0;
        for (uint64_t i = n - 49; i <= n; i++) trade += trades[i];
        ASSERT_EQ(x[7], double(trade));
    }
}

TEST(Model, SoftmaxIsStableAndSumsToOne) {
    features::Model m{};
    m.inverse_scale.fill(1);
    m.weights[2][0] = 1000;
    features::Vector x{};
    auto p = m.predict(x);
    EXPECT_DOUBLE_EQ(p.down, 1.0 / 3);
    x[0] = 5;
    p = m.predict(x);  // exp(5000) would overflow
    EXPECT_EQ(p.up, 1.0);
    EXPECT_EQ(p.down + p.flat, 0.0);
}

TEST(Histogram, Quantiles) {
    auto h = std::make_unique<features::Histogram>();
    for (uint64_t i = 1; i <= 100; i++) h->add(i);
    h->add(10'000'000);
    const double t = features::Clock::ns_per_tick();
    EXPECT_NEAR(h->quantile_ns(0.5), 51 * t, 1e-9);
    EXPECT_NEAR(h->max_ns(), 1e7 * t, 1e-3);
}

TEST(Options, ParseTime) {
    uint64_t ns = 0;
    EXPECT_TRUE(features::parse_time("09:45", ns));
    EXPECT_EQ(ns, features::Hours{}.from);
    for (const char* bad : {"9", "09:60", "09:45x", "", "aa:bb"}) EXPECT_FALSE(features::parse_time(bad, ns)) << bad;
}
