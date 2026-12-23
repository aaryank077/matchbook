// Rolling order book features for one stock. The row writer (training) and the
// predictor (live) both use this file, so they can't disagree about a feature.
//
// update() runs on every book event and does only integer work: it appends one
// entry to a ring of the last 256 events and adjusts running sums. compute()
// turns that state into the 13 doubles. Every value depends only on events
// already applied.
//
// Conventions (tools/features_reference.py implements them independently):
//   * An event is any A/F/E/C/X/D/U message for the stock. A replace is one event.
//   * "Last N events" means the current event and the N-1 before it. A change
//     over N events compares now with the state right after event n-N.
//   * An empty bid has price 0 and an empty ask price infinity, both with size
//     0, for order flow imbalance. While a side is empty, the mid keeps its
//     last two-sided value.
//   * Order flow over N events is divided by the mean of (bid size + ask
//     size) / 2 after each of the same N events.
//   * "Best 5 cents" is the best price and the 4 cents behind it, on each side.
//   * Trades are executions of displayed orders (E and C). Hidden-order trades
//     (P) don't change the book, so they aren't events and aren't counted.
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

#include "book.h"
#include "replay/replayer.hpp"

namespace features {

inline constexpr size_t kCount = 13;
using Vector = std::array<double, kCount>;

inline constexpr std::array<const char*, kCount> kNames = {
    "spread_cents", "queue_imbalance", "imbalance_5c",  "weighted_mid_minus_mid",
    "ofi_10",       "ofi_50",          "ofi_200",       "signed_trades_50",
    "mid_change_50", "mid_change_200", "mid_moves_200", "log_time_50",
    "minutes_since_open"};

inline constexpr uint64_t kRowEvery = 10;
inline constexpr uint64_t kLongest = 200;  // the longest window, in events

inline constexpr uint64_t kSecond = 1'000'000'000;
inline constexpr uint64_t kOpen = (9 * 3600 + 30 * 60) * kSecond;

// Half-open range of timestamps (ns since midnight) in which rows are written.
struct Hours {
    uint64_t from = (9 * 3600 + 45 * 60) * kSecond;
    uint64_t to = (15 * 3600 + 45 * 60) * kSecond;
    bool contains(uint64_t ts) const { return ts >= from && ts < to; }
};

// (a - b) / (a + b), or 0 when both are 0.
inline double imbalance(uint64_t a, uint64_t b) {
    return a + b == 0 ? 0.0 : (double(a) - double(b)) / double(a + b);
}

// One term of Cont, Kukanov and Stoikov's order flow imbalance.
inline int64_t order_flow(const replay::TopOfBook& prev, const replay::TopOfBook& now) {
    constexpr int64_t kInf = std::numeric_limits<int64_t>::max();
    const int64_t pa = prev.ask == 0 ? kInf : prev.ask, na = now.ask == 0 ? kInf : now.ask;
    int64_t e = 0;
    if (now.bid >= prev.bid) e += int64_t(now.bid_qty);
    if (now.bid <= prev.bid) e -= int64_t(prev.bid_qty);
    if (na <= pa) e -= int64_t(now.ask_qty);
    if (na >= pa) e += int64_t(prev.ask_qty);
    return e;
}

class State {
public:
    // Call once per book event, after the book has applied it.
    void update(const replay::TopOfBook& top, int64_t signed_trade, uint64_t timestamp) {
        const Entry& last = at(n_);
        Entry e;
        e.timestamp = timestamp;
        e.flow = order_flow(top_, top);
        e.depth = int64_t(top.bid_qty + top.ask_qty);
        e.trade = signed_trade;
        e.mid2 = top.bid != 0 && top.ask != 0 ? top.bid + top.ask : last.mid2;
        e.mid_moved = last.mid2 != 0 && e.mid2 != last.mid2;
        n_++;
        // Entries before the first event are all zero, so no special case early on.
        const Entry &d10 = at(n_ - 10), &d50 = at(n_ - 50), &d200 = at(n_ - 200);
        flow10_ += e.flow - d10.flow;
        flow50_ += e.flow - d50.flow;
        flow200_ += e.flow - d200.flow;
        depth10_ += e.depth - d10.depth;
        depth50_ += e.depth - d50.depth;
        depth200_ += e.depth - d200.depth;
        trade50_ += e.trade - d50.trade;
        moves200_ += e.mid_moved - d200.mid_moved;
        ring_[n_ % kRing] = e;
        top_ = top;
    }

    uint64_t events() const { return n_; }
    const replay::TopOfBook& top() const { return top_; }

    // Both sides quoted now, and a known mid 200 events ago.
    bool ready() const { return top_.bid != 0 && top_.ask != 0 && n_ > kLongest && at(n_ - kLongest).mid2 != 0; }

    // Does the current event get a training row?
    bool is_row(const Hours& h) const { return n_ % kRowEvery == 0 && ready() && h.contains(at(n_).timestamp); }

    // Requires ready(). `book` must be the book that produced the last update().
    void compute(const mb_book* book, Vector& x) const {
        const Entry &now = at(n_), &e50 = at(n_ - 50), &e200 = at(n_ - 200);
        uint64_t bid5 = top_.bid_qty, ask5 = top_.ask_qty;
        for (int64_t i = 1; i < 5; i++) {
            bid5 += mb_depth(book, MB_BUY, top_.bid - i);
            ask5 += mb_depth(book, MB_SELL, top_.ask + i);
        }
        const double spread = double(top_.ask - top_.bid);
        const double qi = imbalance(top_.bid_qty, top_.ask_qty);
        x[0] = spread;
        x[1] = qi;
        x[2] = imbalance(bid5, ask5);
        // (bid * ask_qty + ask * bid_qty) / (bid_qty + ask_qty) - (bid + ask) / 2, simplified.
        x[3] = spread * qi / 2;
        x[4] = per_depth(flow10_, depth10_, 10);
        x[5] = per_depth(flow50_, depth50_, 50);
        x[6] = per_depth(flow200_, depth200_, 200);
        x[7] = double(trade50_);
        x[8] = double(now.mid2 - e50.mid2) / 2;
        x[9] = double(now.mid2 - e200.mid2) / 2;
        x[10] = double(moves200_);
        x[11] = std::log(double(now.timestamp - e50.timestamp + 1));  // ns; + 1 because a burst can take 0
        x[12] = (double(now.timestamp) - double(kOpen)) / (60.0 * double(kSecond));
    }

private:
    struct Entry {
        uint64_t timestamp = 0;
        int64_t flow = 0, depth = 0, trade = 0;
        int64_t mid2 = 0;  // bid + ask, so it stays an integer
        int64_t mid_moved = 0;
    };
    static constexpr uint64_t kRing = 256;
    static_assert(kRing > kLongest && (kRing & (kRing - 1)) == 0);  // unsigned wraparound needs a power of two

    static double per_depth(int64_t flow, int64_t depth_sum, int64_t n) {
        return depth_sum == 0 ? 0.0 : double(flow * 2 * n) / double(depth_sum);
    }
    const Entry& at(uint64_t n) const { return ring_[n % kRing]; }

    std::array<Entry, kRing> ring_{};
    uint64_t n_ = 0;
    replay::TopOfBook top_;
    int64_t flow10_ = 0, flow50_ = 0, flow200_ = 0;
    int64_t depth10_ = 0, depth50_ = 0, depth200_ = 0;
    int64_t trade50_ = 0, moves200_ = 0;
};

// One training row on disk, little-endian with no padding; read by
// analysis/dataset.py and tools/features_reference.py. Files start with kRowMagic.
struct Row {
    uint64_t timestamp;
    uint64_t event;  // 1 for the stock's first book event of the day
    int32_t bid, ask;  // cents
    Vector x;
};
static_assert(sizeof(Row) == 24 + 8 * kCount);
inline constexpr char kRowMagic[9] = "MBROWS01";

}  // namespace features
