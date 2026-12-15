// Tests for the multi-threaded replay: the SPSC ring, the ApplyGate (the
// "deny write" writer count), ordered book locking, and a parallel rebuild of
// the TWTR/GILD fixture checked against the single-threaded one, with
// snapshots taken from another thread while it runs.
//
// Run under ThreadSanitizer with `make tsan`, which is where the data-race
// claims in concurrency.hpp and parallel.hpp are actually checked.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "itch/reader.hpp"
#include "replay/concurrency.hpp"
#include "replay/parallel.hpp"
#include "replay/replayer.hpp"
#include "replay/spsc_ring.hpp"
#include "snapshot.h"

namespace fs = std::filesystem;
using namespace replay;

namespace {

const char* fixture_path() {
    const char* p = std::getenv("MB_FIXTURE");
    return p != nullptr ? p : "build/fixture.itch";
}

Config fixture_config() {
    Config cfg;
    cfg.symbols = {"TWTR", "GILD"};
    cfg.max_orders = 65536;
    cfg.max_price_cents = 20'000;  // $200: both stocks trade far below it, and small books build fast under TSan
    return cfg;
}

struct OrderRow {
    uint64_t id;
    mb_side side;
    int64_t price;
    uint32_t qty;
    bool operator==(const OrderRow&) const = default;
};

std::vector<OrderRow> orders_of(const mb_book* b) {
    std::vector<OrderRow> out;
    mb_for_each_order(
        b,
        [](void* ctx, uint64_t id, mb_side side, int64_t price, uint32_t qty) {
            static_cast<std::vector<OrderRow>*>(ctx)->push_back({id, side, price, qty});
        },
        &out);
    return out;
}

// Serial replay that calls `at_cut(n)` whenever exactly n book events have
// been applied and n is one of `cuts` (ascending), so one pass over the feed
// can check every snapshot.
template <class Fn>
struct Checkpoints {
    Replayer& rp;
    const std::vector<uint64_t>& cuts;
    Fn at_cut;
    uint64_t seen = 0;
    size_t next = 0;
    void on_directory(const itch::StockDirectory& d) { rp.on_directory(d); }
    void on_other(char, const unsigned char*, size_t) {}
    void on_event(const itch::Event& e) {
        if (rp.book_for(e.locate) == nullptr) return;
        reach();
        rp.on_event(e);
        seen++;
    }
    void reach() {  // also call once after the feed ends
        while (next < cuts.size() && cuts[next] == seen) at_cut(cuts[next++]);
    }
};

fs::path temp_dir(const std::string& name) {
    fs::path p = fs::temp_directory_path() / ("mb_replay_test_" + name + "_" + std::to_string(::getpid()));
    fs::remove_all(p);
    fs::create_directories(p);
    return p;
}

}  // namespace

TEST(SpscRing, DeliversEverythingInOrderAcrossThreads) {
    static SpscRing<uint64_t, 1024> ring;  // static: it's 8 KB of slots plus padding
    constexpr uint64_t kCount = 2'000'000;
    std::thread producer([] {
        for (uint64_t i = 0; i < kCount; i++)
            while (!ring.try_push(i)) std::this_thread::yield();
    });
    uint64_t expect = 0, v;
    while (expect < kCount) {
        if (ring.try_pop(v)) {
            ASSERT_EQ(v, expect);
            expect++;
        }
    }
    producer.join();
    EXPECT_FALSE(ring.try_pop(v));
}

TEST(SpscRing, FullAndEmpty) {
    SpscRing<int, 4> ring;
    int v;
    EXPECT_FALSE(ring.try_pop(v));
    for (int i = 0; i < 4; i++) EXPECT_TRUE(ring.try_push(i));
    EXPECT_FALSE(ring.try_push(99));
    EXPECT_TRUE(ring.try_pop(v));
    EXPECT_EQ(v, 0);
    EXPECT_TRUE(ring.try_push(4));
    for (int i = 1; i <= 4; i++) {
        EXPECT_TRUE(ring.try_pop(v));
        EXPECT_EQ(v, i);
    }
}

// Workers bump plain (non-atomic) counters; the only thing ordering those
// writes before the drainer's reads is the gate. If deny_and_drain returned
// while an event was still being applied, the sum would be off, and TSan would
// report the race.
TEST(ApplyGate, DrainSeesEveryPublishedEventAndNothingMore) {
    ApplyGate gate;
    constexpr int kWorkers = 2;
    constexpr uint64_t kEvents = 200'000;
    std::vector<std::unique_ptr<SpscRing<uint64_t, 256>>> rings;
    for (int i = 0; i < kWorkers; i++) rings.push_back(std::make_unique<SpscRing<uint64_t, 256>>());
    uint64_t applied[kWorkers] = {0, 0};
    std::atomic<bool> done{false};

    std::vector<std::thread> workers;
    for (int w = 0; w < kWorkers; w++) {
        workers.emplace_back([&, w] {
            uint64_t v;
            for (;;) {
                if (rings[w]->try_pop(v)) {
                    applied[w]++;
                    gate.exit();
                } else if (done.load(std::memory_order_acquire)) {
                    while (rings[w]->try_pop(v)) {
                        applied[w]++;
                        gate.exit();
                    }
                    return;
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }
    std::thread producer([&] {
        for (uint64_t i = 0; i < kEvents; i++) {
            gate.enter();
            while (!rings[i % kWorkers]->try_push(i)) std::this_thread::yield();
        }
    });

    int drains = 0;
    uint64_t last = 0;
    while (last < kEvents) {
        const uint64_t cut = gate.deny_and_drain();
        // Not EXPECT_EQ(gate.in_flight(), 0): a producer bouncing off the deny
        // flag holds a transient +1 (enter() increments, sees the flag, backs
        // out) without publishing anything. What must hold is the count of
        // applied events.
        EXPECT_EQ(applied[0] + applied[1], cut);  // every published event, nothing in progress
        EXPECT_GE(cut, last);
        last = cut;
        gate.allow();
        drains++;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    producer.join();
    done.store(true, std::memory_order_release);
    for (auto& t : workers) t.join();
    EXPECT_EQ(applied[0] + applied[1], kEvents);
    EXPECT_GT(drains, 1);
}

TEST(ApplyGate, TwoDeniersMustBothAllow) {
    ApplyGate gate;
    gate.deny_and_drain();
    gate.deny_and_drain();
    gate.allow();
    std::atomic<bool> entered{false};
    std::thread producer([&] {
        gate.enter();  // blocks until the second allow()
        entered = true;
        gate.exit();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(entered.load());
    gate.allow();
    producer.join();
    EXPECT_TRUE(entered.load());
}

// Two threads that each need the same three books, asking for them in
// opposite orders. Locking in the order asked would deadlock almost at once;
// BookLocks sorts by locate first. A hang here is the failure.
TEST(BookLocks, OppositeRequestOrdersDoNotDeadlock) {
    Replayer::Book a, b, c;
    a.locate = 1;
    b.locate = 2;
    c.locate = 3;
    uint64_t shared = 0;  // guarded by holding all three
    auto run = [&](std::vector<Replayer::Book*> order) {
        for (int i = 0; i < 100'000; i++) {
            BookLocks locks(order);
            shared++;
        }
    };
    std::thread t1(run, std::vector<Replayer::Book*>{&a, &b, &c});
    std::thread t2(run, std::vector<Replayer::Book*>{&c, &b, &a});
    t1.join();
    t2.join();
    EXPECT_EQ(shared, 200'000u);
}

TEST(ParallelReplay, MatchesSingleThreadedReplay) {
    itch::MappedFile f(fixture_path());
    Replayer serial(fixture_config());
    itch::parse(f.bytes(), serial);

    for (unsigned workers : {1u, 2u, 3u}) {
        ParallelReplayer par(fixture_config(), workers);
        itch::parse(f.bytes(), par);
        par.finish();
        size_t compared = 0;
        for (const auto& sb : serial.books()) {
            if (!sb) continue;
            const Replayer::Book* pb = par.replayer().book_for(sb->locate);
            ASSERT_NE(pb, nullptr);
            EXPECT_EQ(pb->counts.events, sb->counts.events) << sb->symbol << " workers=" << workers;
            EXPECT_EQ(pb->violations.total(), 0u);
            EXPECT_EQ(Replayer::top(pb->book), Replayer::top(sb->book));
            EXPECT_EQ(orders_of(pb->book), orders_of(sb->book));
            compared++;
        }
        EXPECT_EQ(compared, 2u);
    }
}

// Snapshots taken by another thread while the feed runs, and a third thread
// reading top of book throughout. Each snapshot must equal the book after
// exactly `cut` events: a consistent point in the feed for both stocks.
TEST(ParallelReplay, ConcurrentSnapshotsAreConsistentCuts) {
    itch::MappedFile f(fixture_path());
    const fs::path root = temp_dir("snapshots");
    ParallelReplayer par(fixture_config(), 2);

    std::atomic<bool> parsing{true};
    std::vector<std::pair<uint64_t, fs::path>> taken;
    std::thread snapshotter([&] {
        // Creating a book is slow under sanitizers; start once both exist, or
        // every snapshot could land before the directory messages.
        while (parsing.load() && par.tracked_books() < 2) std::this_thread::yield();
        for (int i = 0; parsing.load() && i < 50; i++) {
            const fs::path dir = root / std::to_string(i);
            fs::create_directories(dir);
            uint64_t cut = 0;
            EXPECT_TRUE(par.snapshot_all(dir.string(), &cut));
            taken.emplace_back(cut, dir);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    std::thread reader([&] {
        uint64_t reads = 0;
        while (parsing.load()) {
            for (uint16_t locate = 0; locate < 16000; locate += 997) (void) par.top(locate);
            reads++;
        }
        EXPECT_GT(reads, 0u);
    });
    itch::parse(f.bytes(), par);
    parsing = false;
    snapshotter.join();
    reader.join();
    par.finish();

    ASSERT_FALSE(taken.empty());
    size_t checked = 0;
    std::vector<uint64_t> cuts;
    for (const auto& t : taken) cuts.push_back(t.first);  // ascending: the gate's count only grows
    ASSERT_TRUE(std::is_sorted(cuts.begin(), cuts.end()));
    Replayer serial(fixture_config());
    size_t ti = 0;
    auto check = [&](uint64_t cut) {
        for (; ti < taken.size() && taken[ti].first == cut; ti++) {
            for (const auto& b : serial.books()) {
                if (!b) continue;
                const fs::path file = taken[ti].second / (b->symbol + ".mbs");
                if (!fs::exists(file)) continue;  // snapshot taken before the stock's directory message
                mb_book* loaded =
                    mb_book_create(fixture_config().max_price_cents, fixture_config().max_orders, nullptr, nullptr);
                uint64_t seq = 0;
                EXPECT_EQ(snapshot_load(loaded, file.c_str(), &seq), SNAP_OK);
                EXPECT_EQ(seq, cut);
                EXPECT_EQ(orders_of(loaded), orders_of(b->book)) << b->symbol << " at event " << cut;
                mb_book_destroy(loaded);
                checked++;
            }
        }
    };
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    Checkpoints<decltype(check)> cp{serial, cuts, check};
    itch::parse(f.bytes(), cp);
    cp.reach();
    EXPECT_EQ(ti, taken.size());
    EXPECT_GT(checked, 0u);
    std::printf("checked %zu book snapshots from %zu cuts, first at event %llu, last at %llu of %llu\n", checked,
                taken.size(), (unsigned long long) taken.front().first, (unsigned long long) taken.back().first,
                (unsigned long long) par.events());
    fs::remove_all(root);
}
