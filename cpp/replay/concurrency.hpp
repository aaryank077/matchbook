// Synchronization for the multi-threaded replay, carried over from the Pintos
// projects (CMSC 23000):
//
//   ApplyGate   the "deny write" pattern from the project 4 inode: a count of
//               writers in progress plus a flag that blocks new ones. A
//               snapshot sets the flag, waits for the count to reach zero, and
//               then sees every book at the same point in the feed.
//   lock_books  the project 3 lock-ordering rule (design doc B5): whoever needs
//               several books locks them in one global order (ascending stock
//               locate), so two such threads can never each hold a lock the
//               other is waiting for.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

#include "replay/replayer.hpp"

namespace replay {

// "Writers" here are events in flight: counted from the moment the producer
// commits to publishing one until a worker has applied it. Counting from
// publication, not from when a worker starts, is what makes the cut exact:
// an event sitting in a queue is still in flight.
class ApplyGate {
public:
    // Producer, before publishing an event. Blocks while a snapshot is denying writes.
    void enter() {
        for (;;) {
            // Increment first, then check the flag. deny_and_drain does the
            // opposite (set the flag, then read the count). With seq_cst on
            // both, at least one side sees the other: either this thread sees
            // the flag and backs out, or the drainer sees the increment and
            // waits for it.
            in_flight_.fetch_add(1, std::memory_order_seq_cst);
            if (!denied_.load(std::memory_order_seq_cst)) return;
            exit_uncounted();
            std::unique_lock<std::mutex> lk(m_);
            cv_.wait(lk, [&] { return !denied_.load(std::memory_order_seq_cst); });
        }
    }

    // Worker, after applying the event (and releasing the book's lock).
    void exit() {
        completed_.fetch_add(1, std::memory_order_relaxed);
        exit_uncounted();
    }

    // Blocks new events, then waits until every event already published has
    // been applied. Several threads may deny at once (a count, like
    // deny_write_cnt); writes resume when the last one calls allow().
    // Returns the number of events applied so far: the snapshot's cut.
    uint64_t deny_and_drain() {
        std::unique_lock<std::mutex> lk(m_);
        ++deny_count_;
        denied_.store(true, std::memory_order_seq_cst);
        cv_.wait(lk, [&] { return in_flight_.load(std::memory_order_seq_cst) == 0; });
        return completed_.load(std::memory_order_relaxed);
    }

    void allow() {
        {
            std::lock_guard<std::mutex> lk(m_);
            if (--deny_count_ == 0) denied_.store(false, std::memory_order_seq_cst);
        }
        cv_.notify_all();
    }

    uint64_t in_flight() const { return in_flight_.load(std::memory_order_seq_cst); }

private:
    void exit_uncounted() {
        // The last event out wakes a waiting drainer. Taking the mutex before
        // notifying means the drainer is either still before its check (and
        // will see zero) or already waiting (and gets the notification).
        if (in_flight_.fetch_sub(1, std::memory_order_seq_cst) == 1 && denied_.load(std::memory_order_seq_cst)) {
            std::lock_guard<std::mutex> lk(m_);
            cv_.notify_all();
        }
    }

    std::atomic<uint64_t> in_flight_{0};
    std::atomic<uint64_t> completed_{0};
    std::atomic<bool> denied_{false};
    unsigned deny_count_ = 0;  // guarded by m_
    std::mutex m_;
    std::condition_variable cv_;
};

// Locks a set of books in ascending locate order and unlocks them on destruction.
class BookLocks {
public:
    explicit BookLocks(std::vector<Replayer::Book*> books) : books_(std::move(books)) {
        std::sort(books_.begin(), books_.end(),
                  [](const Replayer::Book* a, const Replayer::Book* b) { return a->locate < b->locate; });
        books_.erase(std::unique(books_.begin(), books_.end()), books_.end());
        for (auto* b : books_) b->mu.lock();
    }
    ~BookLocks() {
        for (auto it = books_.rbegin(); it != books_.rend(); ++it) (*it)->mu.unlock();
    }
    BookLocks(const BookLocks&) = delete;
    BookLocks& operator=(const BookLocks&) = delete;

    const std::vector<Replayer::Book*>& books() const { return books_; }

private:
    std::vector<Replayer::Book*> books_;
};

}  // namespace replay
