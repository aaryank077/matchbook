# matchbook: ITCH 5.0 replay + SPSC ring buffer, scope

Resume line to earn:
> C++20 ITCH 5.0 replayer that rebuilds NASDAQ order books on a C matching engine: X M msgs/sec across a
> lock-free SPSC ring buffer, p99 Y ns parse-to-book, validated against every execution in a full trading day.

## The one design point to get right first

ITCH is not order flow for a matching engine. It is NASDAQ's record of a book that has **already been
matched**. An `A` (Add) is an order that rested, and an `E` (Executed) says a resting order got hit by an
aggressor that never appears as its own message. So replay means **rebuilding the book**, not re-matching it:

| ITCH message | Book operation | Engine call |
|---|---|---|
| `A` / `F` Add (with/without MPID) | rest order | `mb_limit` (must produce **zero** trades) |
| `E` Executed | reduce resting qty | **new** `mb_reduce(id, qty)` |
| `C` Executed with price | reduce resting qty | `mb_reduce` (price may differ from the resting price, so count those) |
| `X` Cancel (partial) | reduce resting qty | `mb_reduce` |
| `D` Delete | remove | `mb_cancel` |
| `U` Replace | remove old id, add new id with new price/qty | `mb_cancel` + `mb_limit` |
| `R` Stock Directory | map stock_locate → symbol | |
| `S`, `P`, `Q`, `H`, `Y`, `L`, `I`, `N`, `V`, `W`, `K`, `J`, `h`, `B` | not book-changing | parse, count, skip |

That gives you free correctness checks against real data. Every one of these is an invariant the replayer
asserts and counts:
- an Add never trades (if it does, your book is wrong or crossed)
- every E/C/X/D/U references an order that is resting, with enough qty
- after the close the book matches the expected state (or is empty after the final deletes)

## Engine changes (small, in C)

1. `extern "C"` guards in all `include/*.h` so C++ can link the existing library unchanged.
2. `mb_status mb_reduce(mb_book *, uint64_t id, uint32_t qty)`: lower qty in place without losing time
   priority; remove at 0. Add unit tests and teach `tools/reference.py` and the fuzzer the new op.
3. **Prices:** ITCH prices are fixed-point with 4 decimals. Stocks ≥ $1 quote in pennies (Reg NMS 612),
   so divide by 100 and **count** any price that isn't a whole cent instead of silently rounding. A $200
   stock is then 20,000 levels per side, which works with the directly indexed array.
4. **One `mb_book` per symbol**, indexed by `stock_locate` (a 2-byte field, so a flat array works).
   Start with a symbol filter (`--symbols AAPL,MSFT,SPY,TSLA`), then try the full day once it works.

## C++ side (new `cpp/` directory)

- `itch/parser.hpp`: zero-copy decoding over an `mmap`ed file. Each message has a 2-byte big-endian
  length prefix; fields are big-endian (`std::byteswap`, C++23, or a small `be16/be32/be64` helper);
  timestamps are 6 bytes of ns since midnight. Emit a fixed-size normalized `Event` struct.
  Validate each message's length against its type.
- `spsc_ring.hpp`: `template <class T, size_t N>` with N a power of two. Head and tail are
  `std::atomic<size_t>` on separate cache lines (`alignas(64)`, since your machine is Intel). Use acquire/release
  ordering only, and keep a **cached copy of the other side's index** so most pushes and pops don't touch the
  shared line. Batch pop is optional.
- `replay.cpp`: thread 1 parses and pushes events, thread 2 pops them and applies them to the books. `--threads 1`
  runs the same code inline so you can compare.

## Tests

- **Parser:** a hand-built binary fixture for each message type (GoogleTest).
- **Differential, same idea as your existing fuzzer:** a ~100-line Python `struct` decoder and book
  replayer. Compare top-of-book after every Nth message for the first few million messages of the day.
- **Ring buffer:** a stress test that pushes 0..N (with N around 10^8) and checks the consumer sees exactly that sequence.
  Run it under **ThreadSanitizer** (`-fsanitize=thread`) in CI. Also run a deliberately broken version
  (relaxed ordering) and say in the README whether TSan or the test catches it.

## What to measure (this becomes the README section)

| Measurement | Why it's interesting |
|---|---|
| msgs/sec: parse only, parse+book single-thread, two threads over the ring | shows what the ring buys (or doesn't) |
| p50/p99/p99.9 latency from enqueue to book applied | queueing cost on the hot path |
| ring capacity sweep (e.g. 2^8 to 2^16) | backpressure vs cache footprint |
| with vs without the cached-index trick | measured cache-line traffic, the thing interviewers ask about |
| **next-best-price scan cost on real books** | your README already flags the tick-by-tick scan for sparse books. Real data shows whether it matters; if it does, add the bitmap of non-empty levels and report before and after |
| messages by type, invariant violations, non-penny prices | shows you understood the data |

Caveats to state honestly: macOS can't pin threads (affinity is only a hint), so run the headline
numbers on Linux (CI or a lab machine) with `taskset`, and say which machine produced which number.

## Data

NASDAQ's public samples: `https://emi.nasdaq.com/ITCH/Nasdaq ITCH/`, for example
`12302019.NASDAQ_ITCH50.gz` (3.5 GB gzipped, roughly 10+ GB raw). Never commit it. Add a
`tools/fetch_itch.sh` and cut a small checked-in fixture (first ~1 MB of messages for a few symbols) for CI.

## Build

Keep the Makefile and add `make cpp`, `make itch-test`, `make tsan`, `make replay FILE=...` with
`clang++ -std=c++20 -O2`. GoogleTest comes from `brew install googletest` locally and `libgtest-dev` in CI.

## Milestones

**Day 1**
1. Engine prep: `extern "C"`, `mb_reduce` with tests, fuzzer/reference updated. *(~2h)*
2. Parser and fixtures, plus a message-count summary of the full sample file. *(~3h)*
3. Single-threaded replay for 4 symbols with all invariants passing; then the Python differential check. *(~3h)*

**Day 2**
4. SPSC ring with the TSan stress test; two-thread pipeline. *(~3h)*
5. Benchmarks, latency CSV through your existing pandas analysis, and the README section. *(~3h)*
6. Stretch: bitmap of non-empty levels if the scan shows up in profiles; full-day, all-symbol replay.

**Later (feeds project 4):** emit top-of-book snapshots to Parquet/CSV for the order-book signal research.

## Decisions for you
- GoogleTest (recognizable name) or doctest (single header, no install). Plan assumes GoogleTest.
- Leave the engine in C (recommended: "C core, C++ feed handler" is a realistic split) or also wrap it in
  a C++ `Book` class.
