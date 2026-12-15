# matchbook: ITCH 5.0 replay + SPSC ring buffer, scope and status

This started as a two-day plan. It now records what was built against that plan, what wasn't, and
what was added beyond it. Status as of 2026-12-15; the README has the measurements and details.

Resume line, limited to what the repo backs up:
> C++20 NASDAQ ITCH 5.0 replayer that rebuilds order books on a C matching engine: decodes a full
> trading day (268.7M messages, 8.25 GB) with zero errors, rebuilds the 20 busiest books with zero
> invariant violations, and matches an independent Python model on all 648,050 top-of-book changes;
> parser and worker threads over lock-free SPSC rings, with consistent cross-book snapshots checked
> under ThreadSanitizer.

The original line also promised "p99 Y ns parse-to-book". Per-message latency isn't measured yet
(see Not done), so leave it out until it is.

## Status at a glance

| Area | Status |
|---|---|
| Engine prep (`extern "C"`, `mb_reduce`, fuzzer and reference model) | Done |
| ITCH decoder and per-type fixtures | Done |
| Single-threaded rebuild with invariants, Python differential check | Done (full day, 20 symbols) |
| SPSC ring and multi-threaded pipeline | Done (parser + N workers) |
| ThreadSanitizer in CI | Done (Linux) |
| Throughput benchmarks | Done, on a macOS laptop |
| Latency, ring-capacity and cached-index measurements | Not done |
| Bitmap of non-empty levels | Not done |
| All-symbol full-day replay | Not done |
| Snapshots, segmented WAL, clock cache, gate and lock ordering | Built beyond the plan |

## The design point (unchanged, and it held up)

ITCH is not order flow for a matching engine. It is NASDAQ's record of a book that has **already been
matched**. An `A` (Add) is an order that rested, and an `E` (Executed) says a resting order got hit by an
aggressor that never appears as its own message. So replay means **rebuilding the book**, not re-matching it:

| ITCH message | Book operation | Engine call |
|---|---|---|
| `A` / `F` Add (with/without MPID) | rest order | `mb_limit` (must produce **zero** trades) |
| `E` Executed | reduce resting qty | `mb_reduce(id, qty)`; must be at the best price |
| `C` Executed with price | reduce resting qty | `mb_reduce` (price may differ, e.g. the opening cross) |
| `X` Cancel (partial) | reduce resting qty | `mb_reduce` |
| `D` Delete | remove | `mb_cancel` |
| `U` Replace | remove old id, add new id on the same side | `mb_lookup` for the side, `mb_cancel` + `mb_limit` |
| `R` Stock Directory | map stock_locate → symbol | |
| everything else | not book-changing | parse, count, skip |

The replayer checks these invariants on every message and exits nonzero if any fail
(`cpp/replay/replayer.hpp`):
- an Add never trades
- every E/C/X/D/U refers to a resting order with enough shares
- every `E` hits an order at the best price on its side
- no Add reuses a resting order's reference number

On the full day, all 20 books are also empty at the close.

## Engine changes (done)

1. `extern "C"` guards in every `include/*.h`.
2. `mb_reduce`: lowers quantity in place without losing time priority and removes the order at 0. It
   has unit tests, and `tools/reference.py` and the fuzzer know the `X` op.
3. **Prices** are stored as integer cents. The decoder counts any price that isn't a whole cent
   instead of rounding it.
   - On the sample day, every add or replace at $1 or more is a whole cent. The 0.57% of prices
     under $1 can be sub-penny.
   - Orders the cents-indexed book can't hold go in a side table, counted by reason: off grid, above
     `--max-price` (catches the $199,999.99 placeholders), or would cross. Later messages about them
     are still checked.
4. **One `mb_book` per symbol**, indexed by `stock_locate`, with a `--symbols` filter.

## C++ side (done, with different file names)

- **Decoder:** `cpp/itch/itch.hpp` and `reader.hpp`, not `parser.hpp`.
  - Zero-copy decoding over an mmapped file, or streaming from a pipe
    (`gzip -dc day.gz | build/itch_stats -`), carrying messages split across reads.
  - Every message's length is checked against its type.
  - The book-changing types become one 40-byte `Event`.
- **Ring:** `cpp/replay/spsc_ring.hpp`, as planned: a power-of-two capacity, head and tail on separate
  64-byte lines, acquire/release only, and a cached copy of the other side's index. No batch pop.
- **Pipeline:** `cpp/replay/parallel.hpp` and `itch_replay --threads N`, with N workers, not just two.
  - Each stock belongs to one worker (`locate % N`).
  - `--threads 0` (the default) runs everything on one thread.

## Tests (done, with differences)

- **Decoder:** GoogleTest fixtures for each message type, plus streaming tests that split messages at
  every offset.
- **Differential:** `tools/itch_book_reference.py` compares *every* top-of-book change, not every Nth.
  - 648,050 changes over 5 symbols in the first 1 GB of the day match.
  - CI runs it on a 558 KB TWTR/GILD fixture (23,218 changes).
  - The two-worker run must write the same file as the single-threaded one.
- **Ring:** a 2M-value ordered stress test, rather than the planned ~10^8.
- **ThreadSanitizer:** runs in CI on Linux (`make tsan`). It can't run on macOS here: its runtime
  crashes at startup, as ASan's does.
- **Broken-version check:** done for the gate rather than the ring. Making the drain skip its wait
  makes TSan report a data race. The planned relaxed-ordering ring variant was not tried.

## Measured (README has the full tables)

| Measurement | Result |
|---|---|
| Decode only | ~27M msgs/s, ~860 MB/s (1 GB slice, warm cache) |
| Full day, 20 symbols, from `.gz` | 23.5M book events in 34 s, zero violations |
| 1 thread vs parser + workers (1 GB slice, 12 symbols) | 16.3–16.7 vs 17.9–18.3 M msgs/s with 1–2 workers; 4 workers is slower |
| Messages by type, violations, non-penny prices | Done (`itch_stats`, `itch_replay`) |

The ring buys about 8%: the parser decodes every message, and only about 7% reach a tracked book.
All numbers are from a 4-core Intel macOS laptop, so thread placement wasn't pinned.

## Not done

- **Latency:** p50/p99/p99.9 from enqueue to book applied (the missing "p99 Y ns" in the resume line).
- **Ring-capacity sweep:** 2^8 to 2^16; the ring is fixed at 4,096 slots.
- **Cached-index measurement:** with vs. without the cached-index trick.
- **Next-best-price scan cost** on real books, and the bitmap of non-empty levels if it matters.
- **Headline numbers on Linux** with `taskset`.
- **`tools/fetch_itch.sh`:** the full sample is downloaded by hand. The fixture is cut with
  `tools/cut_itch_fixture.py`.
- **Parallel parsing, and an all-symbol full-day replay:** the place more workers would actually pay off.
- **Parquet output:** `--tob` writes CSV only.

## Built beyond the plan

These came from the Pintos VM and file-system projects (README sections "Parallel replay" and
"Bounded recovery"):

- **Consistent snapshots during replay** (`concurrency.hpp`):
  - per-book locks, always taken in ascending locate order;
  - a writer count with deny (`ApplyGate`, after `inode_deny_write`), so `snapshot_all()` saves every
    book at one point in the feed.
  - Tests: 50 snapshots taken mid-feed from another thread, each equal to the single-threaded book
    after exactly that many events.
- **Book snapshots** in an indexed, growable file (`ifile.c`, `snapshot.c`):
  - a 4 KB inode with direct, indirect and doubly indirect pointers;
  - the length is committed only after the data;
  - stale pointers are scrubbed when the file is opened.
- **A segmented, compacting write-ahead log** (`wal.c`, `-d dir`):
  - recovery is a snapshot plus the journal tail;
  - reads go through a clock (second-chance) block cache;
  - `J <seq>` looks up a record by number.
  - On 2M orders, restart went from 0.77 s to 0.28 s and disk use from 61 MB to 6.8 MB.

## Build (as it ended up)

| Target | Runs |
|---|---|
| `make all` | builds every binary |
| `make itch-test` | decoder tests |
| `make itch-replay-test` | fixture rebuild, Python diff, 1 vs 2 threads |
| `make replay-test` | threading tests |
| `make tsan` | threading tests under ThreadSanitizer |

There's no `make cpp` or `make replay FILE=...`; run `build/itch_replay` directly. The default
`c++` compiler is used, with `-std=c++20`. GoogleTest comes from Homebrew locally and from
`libgtest-dev` in CI.

## Decisions made

- **Testing framework:** GoogleTest.
- **Engine language:** stays C, with C++ only in the feed handler and replay ("C core, C++ feed
  handler"). No C++ `Book` wrapper.
