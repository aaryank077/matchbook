// itch_replay: rebuilds the order books of chosen symbols from an ITCH 5.0
// file on the matching engine, checking invariants on every message.
//
//   build/itch_replay --symbols QQQ,SPY,AAPL data/day.NASDAQ_ITCH50
//   gzip -dc data/day.NASDAQ_ITCH50.gz | build/itch_replay --symbols AAPL -
//   build/itch_replay --symbols AAPL --tob build/aapl-tob.csv data/slice.NASDAQ_ITCH50
//   build/itch_replay --symbols QQQ,SPY --threads 2 --snapshot-dir snaps --snapshot-every 1000000 day
//
// --threads N parses on this thread and applies books on N workers
// (cpp/replay/parallel.hpp); 0, the default, does everything on one thread.
// With --snapshot-dir, every --snapshot-every book events (and at the end) all
// books are saved at one consistent point in the feed as <dir>/<SYMBOL>.mbs.
//
// --predict runs the trained model (cpp/features) on every book event of each
// symbol. --predictions DIR also saves the ones on training-row events as
// <dir>/<SYMBOL>.pred, and --latency times each step from --from to --to.
//
// Exits 1 if any invariant is violated (see cpp/replay/replayer.hpp).
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "features/options.hpp"
#include "features/predictor.hpp"
#include "itch/reader.hpp"
#include "replay/parallel.hpp"
#include "replay/replayer.hpp"

// Defines features::kModels. `make features-test` substitutes fixture weights.
#ifdef MB_WEIGHTS_HEADER
#include MB_WEIGHTS_HEADER
#else
#include "features/model_weights.hpp"
#endif

namespace {

int usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s --symbols A,B,... [--max-price DOLLARS] [--max-orders N] [--tob out.csv]\n"
                 "          [--threads N [--snapshot-dir DIR [--snapshot-every EVENTS]]]\n"
                 "          [--predict [--predictions DIR] [--latency] [--from HH:MM] [--to HH:MM]] <file | ->\n",
                 prog);
    return 2;
}

template <class Handler>
itch::StreamResult run(const char* path, Handler& h) {
    if (std::strcmp(path, "-") == 0) return itch::parse_stream(0, h);
    itch::MappedFile f(path);
    const itch::ParseResult r = itch::parse(f.bytes(), h);
    return {r.consumed, r.messages, r.status, r.bad_type, r.bad_length};
}

const features::Model* model_for(const std::string& symbol) {
    for (const auto& m : features::kModels)
        if (m.symbol == symbol) return &m;
    return nullptr;
}

void print_latency_row(const char* name, const features::Histogram& h) {
    std::printf("%-22s %10.0f %10.0f %10.0f %12.0f\n", name, h.quantile_ns(0.5), h.quantile_ns(0.99),
                h.quantile_ns(0.999), h.max_ns());
}

// Times are as read; one "timer alone" is included in each of the first two
// rows and two in the total.
void print_latency(const replay::Replayer& rp) {
    auto all = std::make_unique<features::Latency>();
    for (const auto& b : rp.books())
        if (b) all->merge(*static_cast<const features::Predictor&>(*b->observer).latency());
    auto timer = std::make_unique<features::Histogram>();
    for (int i = 0; i < 1'000'000; i++) {
        const uint64_t t0 = features::Clock::now();
        timer->add(features::Clock::now() - t0);
    }
    std::printf("\n%-22s %10s %10s %10s %12s   (%" PRIu64 " events)\n", "added ns per event", "p50", "p99", "p99.9",
                "max", all->total.count());
    print_latency_row("feature update", all->update);
    print_latency_row("features + prediction", all->predict);
    print_latency_row("total", all->total);
    print_latency_row("timer alone", *timer);
}

}  // namespace

int main(int argc, char** argv) {
    replay::Config cfg;
    const char* path = nullptr;
    const char* tob_path = nullptr;
    const char* snapshot_dir = nullptr;
    unsigned threads = 0;
    uint64_t snapshot_every = 0;
    bool predict = false, latency = false;
    std::string predictions_dir;
    features::Hours hours;
    for (int i = 1; i < argc; i++) {
        const bool has_value = i + 1 < argc;
        if (std::strcmp(argv[i], "--symbols") == 0 && has_value) {
            cfg.symbols = features::split_symbols(argv[++i]);
        } else if (std::strcmp(argv[i], "--max-price") == 0 && has_value) {
            cfg.max_price_cents = std::strtoll(argv[++i], nullptr, 10) * 100;
        } else if (std::strcmp(argv[i], "--max-orders") == 0 && has_value) {
            cfg.max_orders = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--tob") == 0 && has_value) {
            tob_path = argv[++i];
        } else if (std::strcmp(argv[i], "--threads") == 0 && has_value) {
            threads = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--snapshot-dir") == 0 && has_value) {
            snapshot_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--snapshot-every") == 0 && has_value) {
            snapshot_every = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--predict") == 0) {
            predict = true;
        } else if (std::strcmp(argv[i], "--latency") == 0) {
            latency = true;
        } else if (std::strcmp(argv[i], "--predictions") == 0 && has_value) {
            predictions_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--from") == 0 && has_value) {
            if (!features::parse_time(argv[++i], hours.from)) return usage(argv[0]);
        } else if (std::strcmp(argv[i], "--to") == 0 && has_value) {
            if (!features::parse_time(argv[++i], hours.to)) return usage(argv[0]);
        } else if (path == nullptr && argv[i][0] != '-') {
            path = argv[i];
        } else if (path == nullptr && std::strcmp(argv[i], "-") == 0) {
            path = argv[i];
        } else {
            return usage(argv[0]);
        }
    }
    if (path == nullptr || cfg.symbols.empty() || cfg.max_price_cents < 1) return usage(argv[0]);
    if (snapshot_dir != nullptr && threads == 0) {
        std::fprintf(stderr, "--snapshot-dir needs --threads (snapshots use the parallel pipeline's gate)\n");
        return 2;
    }

    if (!predict && (latency || !predictions_dir.empty())) {
        std::fprintf(stderr, "--latency and --predictions need --predict\n");
        return 2;
    }
    if (predict) {
        for (const auto& s : cfg.symbols) {
            if (model_for(s) == nullptr) {
                std::fprintf(stderr, "no trained model for %s\n", s.c_str());
                return 2;
            }
        }
    }
    const auto make_predictor = [&](const std::string& s) -> std::unique_ptr<replay::Replayer::Observer> {
        return std::make_unique<features::Predictor>(*model_for(s), hours,
                                                     predictions_dir.empty() ? "" : predictions_dir + "/" + s + ".pred",
                                                     latency ? std::make_unique<features::Latency>() : nullptr);
    };

    FILE* tob = nullptr;
    if (tob_path != nullptr) {
        tob = std::fopen(tob_path, "w");
        if (tob == nullptr) {
            std::perror(tob_path);
            return 1;
        }
    }

    // One of the two runs; `rp` points at whichever Replayer holds the books.
    std::unique_ptr<replay::Replayer> serial;
    std::unique_ptr<replay::ParallelReplayer> parallel;
    itch::StreamResult res;
    uint64_t snapshot_failures = 0, final_cut = 0;
    const auto t0 = std::chrono::steady_clock::now();
    try {
        if (threads == 0) {
            serial = std::make_unique<replay::Replayer>(cfg);
            if (predict) serial->observe(make_predictor);
            if (tob != nullptr) serial->write_top_of_book(tob);
            res = run(path, *serial);
        } else {
            parallel = std::make_unique<replay::ParallelReplayer>(cfg, threads);
            if (predict) parallel->observe(make_predictor);
            if (snapshot_dir != nullptr) parallel->snapshot_every(snapshot_every, snapshot_dir);
            res = run(path, *parallel);
            if (snapshot_dir != nullptr && !parallel->snapshot_all(snapshot_dir, &final_cut)) snapshot_failures++;
            parallel->finish();
            snapshot_failures += parallel->snapshot_failures();
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const replay::Replayer& rp = serial ? *serial : parallel->replayer();
    if (tob != nullptr) {
        if (parallel) rp.flush_buffered_top_of_book(tob);
        std::fclose(tob);
    }

    uint64_t book_events = 0, violations = 0, found = 0;
    for (const auto& b : rp.books()) {
        if (!b) continue;
        found++;
        book_events += b->counts.events;
        violations += b->violations.total();
    }
    std::printf("%s: %" PRIu64 " messages in %.2f s (%.1f M msgs/s), %" PRIu64 " book events for %" PRIu64
                " of %zu symbols, %s\n",
                path, res.messages, secs, double(res.messages) / secs / 1e6, book_events, found, cfg.symbols.size(),
                threads == 0 ? "1 thread" : (std::to_string(threads) + " worker threads + parser").c_str());
    if (snapshot_dir != nullptr)
        std::printf("snapshots in %s, last at book event %" PRIu64 ", %" PRIu64 " failures\n", snapshot_dir,
                    final_cut, snapshot_failures);
    std::printf("\n");

    std::printf("%-6s %9s %9s %8s %6s %8s %9s %8s | %6s %6s %6s %7s | %8s %8s | %10s %10s | %s\n", "symbol", "events",
                "adds", "exec", "execP", "cancel", "delete", "replace", "offgrd", ">cap", "cross", "outExec", "peak",
                "end", "bid", "ask", "violations");
    for (const auto& bp : rp.books()) {
        if (!bp) continue;
        const auto& b = *bp;
        const auto& c = b.counts;
        const auto& v = b.violations;
        const auto t = replay::Replayer::top(b.book);
        std::printf("%-6s %9" PRIu64 " %9" PRIu64 " %8" PRIu64 " %6" PRIu64 " %8" PRIu64 " %9" PRIu64 " %8" PRIu64
                    " | %6" PRIu64 " %6" PRIu64 " %6" PRIu64 " %7" PRIu64 " | %8" PRIu64 " %8zu | %10.2f %10.2f | ",
                    b.symbol.c_str(), c.events, c.adds, c.executes, c.executes_with_price, c.cancels, c.deletes,
                    c.replaces, c.off_grid, c.above_cap, c.would_cross, c.outside_executions, c.peak_resting,
                    mb_order_count(b.book) + b.outside.size(), double(t.bid) / 100, double(t.ask) / 100);
        if (v.total() == 0) {
            std::printf("0\n");
        } else {
            std::printf("unknown_ref=%" PRIu64 " duplicate_ref=%" PRIu64 " over_reduce=%" PRIu64
                        " exec_not_at_best=%" PRIu64 " engine_traded=%" PRIu64 " pool_full=%" PRIu64 "\n",
                        v.unknown_ref, v.duplicate_ref, v.over_reduce, v.exec_not_at_best, v.engine_traded,
                        v.pool_full);
        }
    }
    if (predict) {
        uint64_t n = 0;
        for (const auto& b : rp.books())
            if (b) n += static_cast<const features::Predictor&>(*b->observer).predictions();
        std::printf("\n%" PRIu64 " predictions\n", n);
        if (latency) print_latency(rp);
    }
    if (found < cfg.symbols.size()) std::printf("\n(some symbols were not in the stock directory)\n");

    if (res.status != itch::Status::Ok) {
        std::printf("\nSTOPPED at byte %" PRIu64 ": %s\n", res.bytes, itch::status_str(res.status));
        return 1;
    }
    return violations == 0 && snapshot_failures == 0 ? 0 : 1;
}
