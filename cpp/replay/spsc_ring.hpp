// Single-producer, single-consumer ring buffer.
//
// head_ (next slot to read) is written only by the consumer and tail_ (next
// slot to write) only by the producer. They sit on separate cache lines so
// the two threads don't fight over one line. Each side also keeps a cached
// copy of the other side's index and re-reads the shared one only when the
// cached value says the ring looks full (producer) or empty (consumer), so
// most operations touch no line the other thread writes.
//
// Ordering: the producer writes the slot, then publishes tail_ with release;
// the consumer reads tail_ with acquire before reading the slot. The same
// pairing on head_ tells the producer a slot is free to reuse.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>

namespace replay {

inline constexpr size_t kCacheLine = 64;

template <class T, size_t N>
class SpscRing {
    static_assert(N >= 2 && (N & (N - 1)) == 0, "capacity must be a power of two");

public:
    bool try_push(const T& v) {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cache_ == N) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ == N) return false;  // full
        }
        buf_[tail & (N - 1)] = v;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    bool try_pop(T& out) {
        const size_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) return false;  // empty
        }
        out = buf_[head & (N - 1)];
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    static constexpr size_t capacity() { return N; }

private:
    alignas(kCacheLine) std::atomic<size_t> head_{0};
    size_t tail_cache_ = 0;  // consumer's copy of tail_
    alignas(kCacheLine) std::atomic<size_t> tail_{0};
    size_t head_cache_ = 0;  // producer's copy of head_
    alignas(kCacheLine) std::array<T, N> buf_{};
};

}  // namespace replay
