// Runs a trained model inside the replay: features are updated and a
// prediction is made on every book event. Predictions on training-row events
// can be saved for comparison with Python, and each step can be timed.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>

#if defined(__x86_64__)
#include <x86intrin.h>
#endif

#include "features/features.hpp"
#include "features/model.hpp"
#include "replay/replayer.hpp"

namespace features {

// Raw clock ticks. The TSC on x86-64 (fenced, so work can't leak across a
// reading), steady_clock elsewhere.
struct Clock {
    static uint64_t now() {
#if defined(__x86_64__)
        _mm_lfence();
        const uint64_t t = __rdtsc();
        _mm_lfence();
        return t;
#else
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
    }
    static double ns_per_tick() {
#if defined(__x86_64__)
        static const double r = [] {
            using C = std::chrono::steady_clock;
            const auto c0 = C::now();
            const uint64_t t0 = now();
            while (C::now() - c0 < std::chrono::milliseconds(50)) {}
            const uint64_t t1 = now();
            return std::chrono::duration<double, std::nano>(C::now() - c0).count() / double(t1 - t0);
        }();
        return r;
#else
        return 1.0;
#endif
    }
};

// Tick counts in fixed buckets, so recording a sample never allocates.
class Histogram {
public:
    void add(uint64_t ticks) {
        buckets_[ticks < kBuckets ? ticks : kBuckets - 1]++;
        n_++;
        if (ticks > max_) max_ = ticks;
    }
    void merge(const Histogram& o) {
        for (size_t i = 0; i < kBuckets; i++) buckets_[i] += o.buckets_[i];
        n_ += o.n_;
        if (o.max_ > max_) max_ = o.max_;
    }
    uint64_t count() const { return n_; }
    double max_ns() const { return double(max_) * Clock::ns_per_tick(); }
    // Smallest value with at least a fraction q of the samples at or below it.
    double quantile_ns(double q) const {
        const uint64_t want = uint64_t(q * double(n_));
        uint64_t seen = 0;
        for (size_t i = 0; i < kBuckets; i++) {
            seen += buckets_[i];
            if (seen > want) return double(i) * Clock::ns_per_tick();
        }
        return max_ns();
    }

private:
    static constexpr size_t kBuckets = 1 << 16;
    std::array<uint64_t, kBuckets> buckets_{};
    uint64_t n_ = 0, max_ = 0;
};

struct Latency {
    Histogram update, predict, total;
    void merge(const Latency& o) {
        update.merge(o.update);
        predict.merge(o.predict);
        total.merge(o.total);
    }
};

// One saved prediction, little-endian; files start with kPredictionMagic.
struct PredictionRow {
    uint64_t event;
    Probabilities p;
};
static_assert(sizeof(PredictionRow) == 32);
inline constexpr char kPredictionMagic[9] = "MBPRED01";

inline FILE* create_file(const std::string& path, const char* magic) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr || std::fwrite(magic, 8, 1, f) != 1) throw std::runtime_error("can't write " + path);
    return f;
}

class Predictor : public replay::Replayer::Observer {
public:
    // `path` empty: don't save. `latency` null: don't time.
    Predictor(const Model& m, Hours hours, const std::string& path, std::unique_ptr<Latency> latency)
        : model_(m), hours_(hours), latency_(std::move(latency)) {
        if (!path.empty()) out_ = create_file(path, kPredictionMagic);
    }
    ~Predictor() override {
        if (out_ != nullptr) std::fclose(out_);
    }
    Predictor(const Predictor&) = delete;
    Predictor& operator=(const Predictor&) = delete;

    void on_book_event(const replay::Replayer::Book& b, const itch::Event& e) override {
        if (latency_ && hours_.contains(e.timestamp)) {
            const uint64_t t0 = Clock::now();
            update(b, e);
            const uint64_t t1 = Clock::now();
            const bool predicted = predict(b);
            const uint64_t t2 = Clock::now();
            if (predicted) {
                latency_->update.add(t1 - t0);
                latency_->predict.add(t2 - t1);
                latency_->total.add(t2 - t0);
            }
        } else {
            update(b, e);
            predict(b);
        }
        if (out_ != nullptr && state_.is_row(hours_)) {
            const PredictionRow r{state_.events(), last_};
            if (std::fwrite(&r, sizeof r, 1, out_) != 1) throw std::runtime_error("prediction write failed");
        }
    }

    // The newest prediction, valid once events() > 0.
    const Probabilities& last() const { return last_; }
    uint64_t predictions() const { return predictions_; }
    const Latency* latency() const { return latency_.get(); }

private:
    void update(const replay::Replayer::Book& b, const itch::Event& e) {
        state_.update(replay::Replayer::top(b.book), b.signed_trade, e.timestamp);
    }
    bool predict(const replay::Replayer::Book& b) {
        if (!state_.ready()) return false;
        Vector x;
        state_.compute(b.book, x);
        last_ = model_.predict(x);
        predictions_++;
        return true;
    }

    const Model& model_;
    Hours hours_;
    State state_;
    Probabilities last_{};
    uint64_t predictions_ = 0;
    std::unique_ptr<Latency> latency_;
    FILE* out_ = nullptr;
};

}  // namespace features
