// Multi-threaded book rebuild: one parser thread, N worker threads.
//
// The thread that calls the parser (the producer) hands each book event to
// the worker that owns its stock (locate % N) through that worker's SPSC
// ring. A book is only ever written by its owner, so events for one stock
// stay in feed order, and different stocks are applied in parallel.
//
// Workers still take the book's mutex while applying, so another thread can
// read a book (top of book, a snapshot) at any time without a data race.
// Any thread may call snapshot_all(), which uses the ApplyGate to stop the
// feed at a message boundary and then saves every book at that same point.
#pragma once

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "replay/concurrency.hpp"
#include "replay/replayer.hpp"
#include "replay/spsc_ring.hpp"
#include "snapshot.h"

namespace replay {

class ParallelReplayer {
public:
    ParallelReplayer(Config cfg, unsigned workers) : rp_(std::move(cfg)) {
        if (workers == 0) workers = 1;
        rp_.buffer_top_of_book(true);
        for (unsigned i = 0; i < workers; i++) queues_.push_back(std::make_unique<Queue>());
        for (unsigned i = 0; i < workers; i++) threads_.emplace_back([this, i] { work(i); });
    }
    ~ParallelReplayer() { finish(); }
    ParallelReplayer(const ParallelReplayer&) = delete;
    ParallelReplayer& operator=(const ParallelReplayer&) = delete;

    // Snapshot every `n` book events into `dir` (from the producer thread). 0 = never.
    void snapshot_every(uint64_t n, std::string dir) {
        snapshot_every_ = n;
        snapshot_dir_ = std::move(dir);
    }

    // Before parsing. Each observer runs on the worker that owns its book.
    void observe(Replayer::ObserverFactory f) { rp_.observe(std::move(f)); }

    // ---- itch handler interface: producer thread only ----

    void on_directory(const itch::StockDirectory& d) {
        rp_.on_directory(d);
        if (Replayer::Book* b = rp_.book_for(d.locate)) {
            std::lock_guard<std::mutex> lk(tracked_mu_);
            if (std::find(tracked_.begin(), tracked_.end(), b) == tracked_.end()) tracked_.push_back(b);
        }
    }

    void on_other(char, const unsigned char*, size_t) {}

    void on_event(const itch::Event& e) {
        Replayer::Book* b = rp_.book_for(e.locate);
        if (b == nullptr) return;
        gate_.enter();
        const Work w{e, seq_++, b};
        Queue& q = *queues_[e.locate % queues_.size()];
        while (!q.try_push(w)) std::this_thread::yield();
        if (snapshot_every_ != 0 && seq_ % snapshot_every_ == 0) {
            if (!snapshot_all(snapshot_dir_)) snapshot_failures_++;
        }
    }

    // ---- any thread ----

    // Stops the feed, waits for every published event to be applied, saves
    // each book as <dir>/<SYMBOL>.mbs with seq = events applied, and resumes.
    // Returns false if any save failed. *cut gets the snapshot's event count.
    bool snapshot_all(const std::string& dir, uint64_t* cut = nullptr) {
        const uint64_t at = gate_.deny_and_drain();
        bool ok = true;
        {
            std::vector<Replayer::Book*> books;
            {
                std::lock_guard<std::mutex> lk(tracked_mu_);
                books = tracked_;
            }
            // The gate already stopped every writer; the locks are for readers
            // and other snapshotters, taken in the one global order.
            BookLocks locks(std::move(books));
            for (Replayer::Book* b : locks.books()) {
                const std::string path = dir + "/" + b->symbol + ".mbs";
                if (snapshot_save(b->book, path.c_str(), at) != SNAP_OK) ok = false;
            }
        }
        gate_.allow();
        if (cut != nullptr) *cut = at;
        return ok;
    }

    // Top of book for a tracked stock, or an empty top if it has no book (yet).
    TopOfBook top(uint16_t locate) {
        Replayer::Book* b = nullptr;
        {
            // Not rp_.book_for(): the producer may be creating that slot right now.
            std::lock_guard<std::mutex> lk(tracked_mu_);
            for (Replayer::Book* t : tracked_)
                if (t->locate == locate) b = t;
        }
        if (b == nullptr) return {};
        std::lock_guard<std::mutex> lk(b->mu);
        return Replayer::top(b->book);
    }

    // Waits for the workers to apply everything and stops them. Idempotent.
    void finish() {
        if (threads_.empty()) return;
        done_.store(true, std::memory_order_release);
        for (auto& t : threads_) t.join();
        threads_.clear();
    }

    size_t tracked_books() {
        std::lock_guard<std::mutex> lk(tracked_mu_);
        return tracked_.size();
    }

    // After finish():
    const Replayer& replayer() const { return rp_; }
    uint64_t events() const { return seq_; }
    uint64_t snapshot_failures() const { return snapshot_failures_; }

private:
    struct Work {
        itch::Event e;
        uint64_t seq;
        Replayer::Book* book;
    };
    using Queue = SpscRing<Work, 4096>;

    void work(unsigned i) {
        Queue& q = *queues_[i];
        Work w;
        unsigned idle = 0;
        for (;;) {
            if (q.try_pop(w)) {
                {
                    std::lock_guard<std::mutex> lk(w.book->mu);
                    rp_.apply(*w.book, w.e, w.seq);
                }
                gate_.exit();
                idle = 0;
            } else if (done_.load(std::memory_order_acquire)) {
                // Everything was pushed before done_ was set; drain what's left.
                while (q.try_pop(w)) {
                    {
                        std::lock_guard<std::mutex> lk(w.book->mu);
                        rp_.apply(*w.book, w.e, w.seq);
                    }
                    gate_.exit();
                }
                return;
            } else if (++idle > 64) {
                std::this_thread::yield();
            }
        }
    }

    Replayer rp_;
    ApplyGate gate_;
    std::vector<std::unique_ptr<Queue>> queues_;
    std::vector<std::thread> threads_;
    std::atomic<bool> done_{false};
    uint64_t seq_ = 0;  // producer only
    uint64_t snapshot_every_ = 0;
    std::string snapshot_dir_;
    uint64_t snapshot_failures_ = 0;
    std::mutex tracked_mu_;
    std::vector<Replayer::Book*> tracked_;  // books the snapshotter may see
};

}  // namespace replay
