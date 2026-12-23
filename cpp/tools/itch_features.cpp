// itch_features: writes feature rows for chosen symbols from an ITCH 5.0 file.
//
//   gzip -dc day.gz | build/itch_features --symbols AAPL,MSFT --out data/2019-01-30 -
//   build/itch_features --symbols TWTR,GILD --from 09:30 --out build/rows build/fixture.itch
//
// Writes <out>/<SYMBOL>.rows (the directory must exist): an 8-byte magic, then
// one features::Row every 10 book events from --from up to but excluding --to
// (New York time, default 09:45 to 15:45). Exits 1 on a decode error, an
// invariant violation or a missing symbol, in which case don't use the rows.
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "features/features.hpp"
#include "features/options.hpp"
#include "features/predictor.hpp"
#include "itch/reader.hpp"
#include "replay/replayer.hpp"

namespace {

class RowWriter : public replay::Replayer::Observer {
public:
    RowWriter(const std::string& path, features::Hours hours)
        : hours_(hours), out_(features::create_file(path, features::kRowMagic)) {}
    ~RowWriter() override {
        if (out_ != nullptr) std::fclose(out_);
    }
    RowWriter(const RowWriter&) = delete;
    RowWriter& operator=(const RowWriter&) = delete;

    void on_book_event(const replay::Replayer::Book& b, const itch::Event& e) override {
        state_.update(replay::Replayer::top(b.book), b.signed_trade, e.timestamp);
        if (!state_.is_row(hours_)) return;
        features::Row r;
        r.timestamp = e.timestamp;
        r.event = state_.events();
        r.bid = int32_t(state_.top().bid);
        r.ask = int32_t(state_.top().ask);
        state_.compute(b.book, r.x);
        if (std::fwrite(&r, sizeof r, 1, out_) != 1) throw std::runtime_error("row write failed");
        rows_++;
    }

    bool close() {
        const bool ok = std::fclose(out_) == 0;
        out_ = nullptr;
        return ok;
    }
    uint64_t rows() const { return rows_; }

private:
    features::Hours hours_;
    features::State state_;
    FILE* out_;
    uint64_t rows_ = 0;
};

int usage(const char* prog) {
    std::fprintf(stderr, "usage: %s --symbols A,B,... --out DIR [--from HH:MM] [--to HH:MM] <file | ->\n", prog);
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    replay::Config cfg;
    features::Hours hours;
    std::string out;
    const char* path = nullptr;
    for (int i = 1; i < argc; i++) {
        const bool has_value = i + 1 < argc;
        if (std::strcmp(argv[i], "--symbols") == 0 && has_value) {
            cfg.symbols = features::split_symbols(argv[++i]);
        } else if (std::strcmp(argv[i], "--out") == 0 && has_value) {
            out = argv[++i];
        } else if (std::strcmp(argv[i], "--from") == 0 && has_value) {
            if (!features::parse_time(argv[++i], hours.from)) return usage(argv[0]);
        } else if (std::strcmp(argv[i], "--to") == 0 && has_value) {
            if (!features::parse_time(argv[++i], hours.to)) return usage(argv[0]);
        } else if (path == nullptr && (argv[i][0] != '-' || std::strcmp(argv[i], "-") == 0)) {
            path = argv[i];
        } else {
            return usage(argv[0]);
        }
    }
    if (path == nullptr || out.empty() || cfg.symbols.empty()) return usage(argv[0]);

    try {
        replay::Replayer rp(cfg);
        rp.observe([&](const std::string& sym) { return std::make_unique<RowWriter>(out + "/" + sym + ".rows", hours); });
        itch::StreamResult res;
        if (std::strcmp(path, "-") == 0) {
            res = itch::parse_stream(0, rp);
        } else {
            itch::MappedFile f(path);
            const itch::ParseResult r = itch::parse(f.bytes(), rp);
            res = {r.consumed, r.messages, r.status, r.bad_type, r.bad_length};
        }
        size_t found = 0;
        bool ok = res.status == itch::Status::Ok;
        for (const auto& b : rp.books()) {
            if (!b) continue;
            found++;
            auto& w = static_cast<RowWriter&>(*b->observer);
            ok = w.close() && b->violations.total() == 0 && ok;
            std::printf("%-6s %10" PRIu64 " events %9" PRIu64 " rows %4" PRIu64 " violations\n", b->symbol.c_str(),
                        b->counts.events, w.rows(), b->violations.total());
        }
        std::printf("%" PRIu64 " messages, decode status: %s\n", res.messages, itch::status_str(res.status));
        if (found != cfg.symbols.size()) {
            std::fprintf(stderr, "only %zu of %zu symbols were in the stock directory\n", found, cfg.symbols.size());
            ok = false;
        }
        return ok ? 0 : 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
