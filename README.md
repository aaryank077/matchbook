# matchbook

[![CI](https://github.com/aaryank077/matchbook/actions/workflows/ci.yml/badge.svg)](https://github.com/aaryank077/matchbook/actions/workflows/ci.yml)

A limit order book matching engine in C: the core of a stock exchange. It
takes buy and sell orders, matches them by price-time priority, and reports
trades. It has a checksummed write-ahead journal for crash recovery, a
differential fuzzer that checks every result against a Python reference model,
and a pandas analysis of per-order latency.

**6.5–8M orders/sec in a single thread, with a 250 ns median and a ~700 ns p99 for limit orders**
(Intel Core i5-1038NG7, macOS, 5M-order synthetic workload).

![Latency distribution and rolling p99](docs/latency.png)

## How it works

```
orders ─► parse ─► journal (WAL + CRC-32) ─► match ─► trades
                                               │
                     price-indexed levels ◄────┤  best bid / ask
                     FIFO per level (intrusive list)
                     order pool (preallocated) + id → order hash map
```

| Piece | What it does | Why |
|---|---|---|
| `include/list.h` | Intrusive doubly linked list (the Pintos kernel's design) | Each price level's FIFO keeps arrival order; an order can be unlinked in O(1) from a pointer to it |
| `src/pool.c` | Fixed-size object pool with a free list threaded through unused slots, like a kernel slab cache | No `malloc` on the matching path; alloc/free are O(1) |
| `src/idmap.c` | Open-addressing hash map with linear probing and backward-shift deletion | O(1) cancel by order id, with no tombstones piling up under heavy cancel traffic |
| `src/book.c` | Price levels as a directly indexed array of integer ticks | Finding a level is one array access; prices never touch floating point |
| `src/journal.c` | Write-ahead log of fixed 32-byte records, each ending in a CRC-32 | On restart, replays valid records and truncates a torn tail, then the book is exactly as it was |
| `src/wal.c` | The journal split into fixed-size segments, compacted into book snapshots | Restart time and disk use depend on the book's size, not on how long the engine has run |
| `src/ifile.c`, `src/snapshot.c` | Snapshots stored in an indexed, growable file (the Pintos project 4 inode) | Grows past 4 GB through indirect blocks; the length is committed only after the data |
| `src/segcache.c` | Clock (second-chance) cache of journal blocks (the Pintos project 3 frame table's eviction) | Recovery and record-by-number lookups read through a small fixed cache |

**Matching rules:** the best price fills first, and the oldest order at a price fills first. Trades
happen at the resting (maker) order's price. A limit order's unfilled remainder rests in the book. A
market order's unfilled remainder is discarded. Rejects: `BAD_ID`, `DUP_ID`, `BAD_PRICE`, `BAD_QTY`,
`FULL` (order pool exhausted), `UNKNOWN_ID` (cancelling an order that isn't resting).

## Usage

```bash
make            # build/matchbook and build/bench
make test       # C unit tests under sanitizers
make fuzz       # 300 differential + crash-recovery runs against tools/reference.py
make bench      # throughput and latency percentiles
make analyze    # pandas latency report + chart (pip install -r analysis/requirements.txt)
make itch-test  # C++ ITCH 5.0 decoder tests (brew install googletest / apt install libgtest-dev)
make itch-replay-test  # rebuild two real NASDAQ books and diff against the Python model
make features-test  # price-prediction features and model vs. the Python reference, leakage check
make analysis-test  # labels and profit arithmetic (needs numpy)
make replay-test  # multi-threaded replay tests (ring, gate, lock order, snapshots)
make serve        # web demo on http://localhost:8080
make serve-test   # web server tests
make tsan         # the same under ThreadSanitizer (Linux; macOS sanitizer runtimes crash here)
```

The CLI reads one order per line and writes trades and rejects:

```
$ printf 'L 1 S 101 5\nL 2 S 100 5\nL 3 B 101 8\nC 1\nP\n' | ./build/matchbook
T 2 3 100 5        # maker 2 sells 5 @ 100 to taker 3
T 1 3 101 3        # then 3 more from maker 1 @ 101
BOOK 0 0 0 0       # order 1 (2 left) cancelled; book is empty
```

Input: `L <id> <B|S> <price> <qty>`, `M <id> <B|S> <qty>`, `C <id>`, `X <id> <qty>` (reduce a resting order,
keeping its place in line, like an exchange feed's execution or partial cancel), `P` (print top of book).
Add `-j journal.bin` to make the book survive restarts, or `-d wal/` for the segmented, compacting
journal (`--segment-records`, `--snapshot-every`, `--cache-blocks`). With `-d`, `J <seq>` prints
journal record number `seq` (`J 5 C 1`), or `J <seq> NONE` if it was compacted away.

## Deployment

`web/server.py` puts a demo page and a JSON endpoint in front of the CLI (`POST /run`, with orders in the
format above as the body). Each request runs on a new, empty book. Nothing is stored, so the journal options
aren't available there. A request is limited to 256 KB and 5 seconds. The `Dockerfile` works on either host:

- **Cloud Run**, from the repository root:
  ```bash
  gcloud run deploy matchbook --source . --region us-central1 --allow-unauthenticated \
    --memory 512Mi --concurrency 20 --max-instances 2
  ```
- **Render:** New → Blueprint, then pick this repository. It reads `render.yaml`.

## Correctness

- **33 C unit tests** cover price-time priority, partial fills, reducing an order without losing priority, order lookup, trading at the maker's price, sweeping
  multiple levels, every reject, pool exhaustion, the journal (CRC-32 test vector, bit flips, torn tails),
  the indexed file, snapshots, the clock cache and WAL recovery (details below).
  They run under UBSan (and ASan on Linux).
- **Differential fuzzing** (`tools/fuzz.py`): random order flow with a tiny price range and id space,
  so orders constantly collide, cross and get reused. The C engine's output must match the
  ~110-line Python reference model byte for byte. 300 runs, 0 mismatches.
- **Crash-recovery fuzzing**: a quarter of fuzz runs write a journal, cut the file at a random byte
  (simulating a torn write), restart, and check that the engine behaves exactly as if only the
  fully written records had arrived. Another quarter do the same with the segmented WAL (below).
- **The fuzzer catches real bugs**: planting a one-character off-by-one in best-ask tracking made
  39 of 40 runs fail.
- **A blind spot, fixed**: a market order could reuse a resting order's id and trade against itself.
  The reference model had the same gap, and the fuzzer only gave market orders fresh ids, so nothing
  caught it. Market orders now reject `DUP_ID` like limit orders, and the fuzzer reuses ids for them
  too (the old engine fails 12 of 40 runs).

## Performance findings

**Page faults on the hot path.** The first benchmark had a p99 of 3.6 µs for limit orders. The id hash
map was allocated with `calloc`, and for large blocks that returns untouched zero pages from `mmap`. The
first insert into each page took a page fault in the middle of matching. Touching every page once at
startup moved that cost out of the trading path:

| | Throughput | Limit p99 |
|---|---|---|
| Before (lazy `calloc` pages) | 5.45M orders/s | 3,577 ns |
| After (pre-faulted) | 6.5–8.1M orders/s | ~700 ns |

**Durability costs throughput.** The journal can `fsync` after every order (nothing acknowledged is
ever lost) or batch N orders per `fsync` (group commit: a crash or power failure can lose up to N−1 orders that were already acknowledged).
Measured end to end through the CLI, including text parsing, on 200k orders:

| Journal | Orders/sec |
|---|---|
| None | 756k |
| fsync every order | 11k |
| fsync every 64 | 197k |
| fsync every 1,024 | 495k |

**Tail latency is mostly the OS.** With `make analyze`, the pandas report shows the p99 holds at
450–640 ns across every 50k-order window. The rare 100 µs+ outliers hit all order types alike, which
points to interrupts and scheduling, not the matching code.

## Real market data: NASDAQ ITCH 5.0

The next step is replaying a full NASDAQ trading day through the engine. ITCH is NASDAQ's
binary feed of every order added, executed, cancelled, deleted and replaced on its book. Because
those orders were already matched by NASDAQ, replay means **rebuilding** each stock's book from the
feed (an add rests, an execution or partial cancel calls `mb_reduce`, a delete calls `mb_cancel`)
rather than matching them again.

Done so far, in C++20 under `cpp/`:

- **Decoder** (`cpp/itch/itch.hpp`): reads messages in place with no copying, checks every
  message's length against the spec for its type, and turns the six book-changing types into one
  40-byte `Event`. It can mmap a decompressed file or stream from a pipe
  (`gzip -dc day.gz | build/itch_stats -`), carrying messages split across reads.
- **Tests** (`cpp/tests/itch_test.cpp`, GoogleTest, under sanitizers): one fixture per message
  type built field by field from the spec layout. Streaming tests split messages at every offset,
  in reads as small as 1 byte.

The NASDAQ sample for 2019-12-30 (`12302019.NASDAQ_ITCH50.gz` from NASDAQ's public sample
files, 3.5 GB) decodes end to end with no errors (`build/itch_stats`):

| | |
|---|---|
| Messages | 268.7M (8.25 GB) across 8,906 symbols |
| Mix | add 44.1% (including MPID-attributed adds), delete 42.6%, replace 8.1%, execute 2.2%, cancel 1.0%, other 2.0% |
| Decode speed | ~27M msgs/s, ~860 MB/s (mmap, 1 GB slice, warm page cache, including the stats bookkeeping) |
| Cross-check | An independent Python walk of the same 1 GB slice finds the same 31,603,673 messages |

The data checks the book rebuild depends on all pass: no timestamp ever goes backwards, every add
is a buy or sell, and every add or replace price of $1 or more is a whole cent. So prices can be
stored as integer cents. The 0.57% under $1 can be sub-penny, and the highest price is $199,999.99,
which looks like a placeholder quote at the price ceiling, not a real price. With directly indexed price levels,
each book's price range has to be sized per symbol, not for that maximum.

### Rebuilding the books

`build/itch_replay` (`cpp/replay/replayer.hpp`) applies each book message to one engine book per
symbol: an add calls `mb_limit`, an execution or partial cancel calls `mb_reduce`, a delete calls
`mb_cancel`, and a replace cancels the old order and adds the new one on the same side (found with
`mb_lookup`, since ITCH replace messages don't carry the side). The engine must never match. On every
message the replayer checks that:

- every execution, cancel and delete refers to an order that is resting and has enough shares
- every plain execution (`E`) hits an order at the best price on its side
- no add reuses a resting order's reference number
- the engine never reports a trade

Orders the cents-indexed book can't hold go in a side table, counted by reason, and later messages
about them are still checked: sub-penny prices under $1, prices above a cap (`--max-price`, default
$2,000; this catches the $199,999.99 placeholders), and adds that would lock or cross the book.

**Full day, 20 busiest symbols** (QQQ, SPY, IWM, TQQQ, AAPL, AMD, MSFT, ...): 23.5M book events
in 34 s straight from the `.gz`, with **zero violations**. Also:

- No add ever would have locked or crossed the book, so the would-cross rule never fired.
- Every one of the 20 books is empty at the close: every order added that day was eventually
  executed, cancelled or deleted, and the count never went negative.
- The off-grid and above-cap orders (0 to 27 per symbol; GOOGL had the most) never traded once.
- Peak resting orders per book ranged from 133 (URTY) to 27,110 (AAPL).

**Differential check.** `tools/itch_book_reference.py` rebuilds the same books independently: it
decodes with Python's `struct` and keeps each book as dicts and heaps, sharing no code with the
decoder or the engine. It writes the top of book (best bid and ask with their sizes) every time it
changes. For QQQ, SPY, AAPL, AMD and MSFT from 03:04 through the 09:30 opening cross to 09:51, the
two replayers agree on all **648,050** top-of-book changes. Making a partial cancel delete the
whole order is caught both ways: about 5–6k unknown-order violations per symbol, and the diff
diverges at line 105.

CI runs the same checks under sanitizers on a 558 KB fixture
(`tests/data/12302019-TWTR-GILD-to-0951.itch.gz`, cut with `tools/cut_itch_fixture.py`): TWTR and
GILD from 03:04 to 09:51, 57,638 messages, with all 23,218 top-of-book changes matching.

Not covered: the Python diff ran on the first 1 GB of the day rather than the whole 8.25 GB
(the full day is checked only by the invariants above), and hidden orders, which never appear in
ITCH, aren't modeled.

### Parallel replay

`itch_replay --threads N` parses on one thread and applies books on N workers
(`cpp/replay/parallel.hpp`). Each stock belongs to one worker (`locate % N`), so a stock's events
stay in feed order. The parser reaches each worker through a lock-free single-producer,
single-consumer ring (`spsc_ring.hpp`). Its head and tail sit on separate cache lines, and each side
keeps a cached copy of the other's index, so most pushes and pops touch no shared line.

Workers also lock each book while applying an event, so other threads can read a book safely. Two
rules from the Pintos projects (`concurrency.hpp`) handle the multi-book cases:

- **Lock order (project 3, design doc B5).** Anything that needs several books locks them in
  ascending locate order, so two such threads can't deadlock.
- **Writer count with deny (project 4's `inode_deny_write`).** `snapshot_all()` can run on any
  thread. It sets a deny flag that stops the parser publishing, then waits until every event
  already published has been applied. Events still in a queue count as in flight, which is what
  makes the cut exact. Every book is then saved at the same point in the feed
  (`--snapshot-dir D --snapshot-every N`).

  The hot path takes no mutex. The parser increments the in-flight count and then checks the flag,
  while the snapshotter sets the flag and then reads the count. Both use `seq_cst`, so at least one
  side always sees the other.

**Measured** on the 1 GB slice with 12 busy symbols (2.29M of 31.6M messages are book events for
them), on a 4-core i5 laptop:

| | Time | M msgs/s |
|---|---|---|
| 1 thread | 1.89–1.94 s | 16.3–16.7 |
| parser + 1 worker | 1.72–1.76 s | 17.9–18.3 |
| parser + 2 workers | 1.75–1.77 s | 17.9–18.0 |
| parser + 4 workers | 2.04–2.05 s | 15.5 |
| parser + 2 workers, 3 consistent snapshots of all 12 books | 1.93 s | 16.3 |

The parser is the bottleneck: it decodes all 31.6M messages, and only about 7% of them reach a
book. Moving the books to another thread hides their cost (about 8% faster), but more workers have
nothing to do. Four workers plus the parser oversubscribe this 4-core machine and run slower.
Parallelism would pay off for an all-symbols replay, or with the parser split across threads.

**Checks.** `make itch-replay-test` requires the two-worker run to write a top-of-book file
identical to the single-threaded one (and so to the Python model). `make replay-test` and
`make tsan` check that:

- the ring delivers 2M values in order across threads;
- a drain sees exactly the events published before it;
- opposite lock requests don't deadlock;
- 1, 2 and 3 workers rebuild order-for-order the same books as one thread;
- 50 snapshots taken from another thread mid-feed, while a third thread reads top of book, each
  equal the single-threaded book after exactly that many events.

TSan passes 8 of 8 runs. If the drain stops waiting for in-flight events, TSan reports a data race.

## Predicting the next price move

Will a stock's mid-price be higher, lower or unchanged 50 book events from now? This part turns the
rebuilt books into 13 features, trains one small model per stock (AAPL, MSFT, AMD, QQQ), and runs
that model inside the replay.

**Result:** the full logistic regression beats the queue-imbalance baseline on log loss for all four
stocks on both held-out days, by 2.1% to 12.3%. Trading on it loses money on every stock and day once the
spread is paid. It adds about 190 ns per book event at the median, which misses the 100 ns target.

```
ITCH ─► Replayer::apply ─► features.hpp ─┬─► itch_features: rows on disk ─► analysis/: label, train, evaluate
                                         └─► model.hpp ◄── model_weights.hpp ◄────────┘
                                                 └─► P(down), P(flat), P(up)
```

- **One feature module.** `cpp/features/features.hpp` feeds both the row writer (`itch_features`)
  and live prediction (`itch_replay --predict`). Rolling sums are integers in a ring of the last 256
  events, so they can't drift. The conventions for empty sides and window edges are at the top of that file.
- **Hook.** The replayer calls one observer per book after each event. It already looked up every
  resting order before reducing it, which is where each trade's direction comes from. Prediction
  also works with `--threads N`.

`make features-test` runs in CI on the TWTR/GILD fixture under sanitizers:

| Check | Result |
|---|---|
| 13 features vs. `tools/features_reference.py` (whole history in lists, every window summed from scratch) | 4,855 rows, 0 mismatches |
| Cut the file at 6 points: rows must be an exact prefix of the full run's | 26,192 rows, 0 differences |
| C++ vs. Python probabilities (arbitrary weights) | largest difference below 1e-14 |
| Top of book with prediction on (1 and 2 threads) vs. off | identical |

Four planted bugs (a window off by one, trade direction flipped, one tie dropped from order flow,
six levels instead of five) each make the feature comparison fail.

**Running it** (about 35 GB of downloads, one file on disk at a time):

```bash
pip install -r analysis/requirements.txt
tools/process_day.sh 2019-10-18 S101819-v50.txt.gz   # first: its name format differs
tools/process_day.sh 2019-01-30 01302019.NASDAQ_ITCH50.gz
tools/process_day.sh 2019-03-27 03272019.NASDAQ_ITCH50.gz
tools/process_day.sh 2019-07-30 07302019.NASDAQ_ITCH50.gz
tools/process_day.sh 2019-08-30 08302019.NASDAQ_ITCH50.gz
tools/process_day.sh 2019-10-30 10302019.NASDAQ_ITCH50.gz
python3 analysis/train.py
python3 analysis/export_weights.py models/logistic.json cpp/features/model_weights.hpp
git add models cpp/features/model_weights.hpp && git commit -m "Freeze the models"
tools/process_day.sh 2019-12-30 12302019.NASDAQ_ITCH50.gz --predict
tools/process_day.sh 2020-01-30 01302020.NASDAQ_ITCH50.gz --predict
python3 analysis/evaluate.py
```

`evaluate.py` refuses to run if the model files aren't committed, if the C++ and Python
probabilities differ by more than 0.00001 on any test row, or if the test days were already scored.

### Results on the test days

Trained on 3.06M rows from five days in 2019 (Jan 30, Mar 27, Jul 30, Aug 30, Oct 18), tuned on
Oct 30, and scored once on Dec 30, 2019 and Jan 30, 2020. The models were committed (`f38be3f`)
before the test days were processed. All eight days decode cleanly with zero violations. Intervals
resample 15-minute blocks. Full numbers are in `models/validation.json` and `models/test.json`.

**Log loss** (lower is better; always guessing one third each scores 1.0986):

| Day | Stock | Rows | Class freq. | Queue imb. | Logistic | LightGBM | Logistic vs. queue imb. (95% interval) | Macro F1, queue imb. → logistic |
|---|---|---|---|---|---|---|---|---|
| 2019-12-30 | AAPL | 124,663 | 1.0278 | 1.0186 | 0.9896 | 0.9765 | +2.84% [+2.38, +3.28] | 0.340 → 0.370 |
| 2019-12-30 | MSFT | 101,622 | 1.0741 | 1.0252 | 0.9718 | 0.9527 | +5.21% [+4.57, +5.93] | 0.413 → 0.478 |
| 2019-12-30 | AMD | 134,003 | 0.7835 | 0.6981 | 0.6124 | 0.5644 | +12.28% [+10.75, +14.10] | 0.280 → 0.481 |
| 2019-12-30 | QQQ | 187,909 | 1.0613 | 0.9901 | 0.9379 | 0.9206 | +5.28% [+4.42, +6.46] | 0.437 → 0.501 |
| 2020-01-30 | AAPL | 169,905 | 1.0203 | 1.0176 | 0.9961 | 0.9887 | +2.12% [+1.41, +2.81] | 0.334 → 0.340 |
| 2020-01-30 | MSFT | 150,159 | 1.1516 | 1.1812 | 1.1248 | 1.0818 | +4.78% [+3.94, +5.58] | 0.325 → 0.402 |
| 2020-01-30 | AMD | 208,659 | 0.9571 | 0.8984 | 0.8021 | 0.7674 | +10.72% [+9.90, +11.59] | 0.254 → 0.451 |
| 2020-01-30 | QQQ | 371,471 | 1.1070 | 1.0910 | 1.0531 | 1.0406 | +3.47% [+3.14, +3.85] | 0.376 → 0.438 |

- **LightGBM does better still,** by 0.8% to 7.8% over logistic regression, but it isn't in the C++.
  A small neural net was tried because of that gap. It lost to LightGBM on all four stocks on the validation
  day, so it was dropped before the test.
- **MSFT on Jan 30, 2020 is a failure in absolute terms.** The logistic model beats both baselines there,
  but at 1.125 it is worse than guessing one third each. Only 25% of rows were flat that day, against
  43% in training, and queue imbalance alone does worse than class frequencies.
- Some of the edge is a move already under way. When the label starts 10 events later (validation day),
  the improvement over class frequencies falls from 2.7% to 1.9% for AAPL, 5.3% to 2.0% for MSFT,
  15.4% to 7.9% for AMD and 8.4% to 2.4% for QQQ.
- Models trained on shuffled labels do no better than class frequencies (10 shuffles per stock).

![Calibration on the test days](docs/calibration.png)

**Profit check** (cents per share per trade; logistic model, threshold set on validation):

| Day | Stock | Trades | Before costs | After spread | After spread and fees (95% interval) |
|---|---|---|---|---|---|
| 2019-12-30 | AAPL | 4,976 | +0.83¢ | -1.78¢ | -2.38¢ [-2.50, -2.24] |
| 2019-12-30 | MSFT | 15,988 | +0.28¢ | -0.98¢ | -1.58¢ [-1.65, -1.50] |
| 2019-12-30 | AMD | 13,588 | +0.30¢ | -0.83¢ | -1.43¢ [-1.44, -1.41] |
| 2019-12-30 | QQQ | 22,631 | +0.36¢ | -0.80¢ | -1.40¢ [-1.44, -1.35] |
| 2020-01-30 | AAPL | 9,951 | +0.68¢ | -3.56¢ | -4.16¢ [-4.65, -3.77] |
| 2020-01-30 | MSFT | 25,808 | +0.23¢ | -1.56¢ | -2.16¢ [-2.28, -2.05] |
| 2020-01-30 | AMD | 29,072 | +0.25¢ | -0.90¢ | -1.50¢ [-1.52, -1.48] |
| 2020-01-30 | QQQ | 44,591 | +0.29¢ | -0.96¢ | -1.56¢ [-1.60, -1.52] |

The direction is right on average, but the 0.2 to 0.8 cent move it captures is smaller than the
spread. No threshold tried was profitable on the validation day either. This is NASDAQ's book alone,
not the best price across all exchanges, so it is approximate.

**Prediction in C++** (Intel Xeon 2.1 GHz cloud VM, predicting on every event, 9:45 to 15:45):

| Check | Target | Dec 30, 2019 | Jan 30, 2020 |
|---|---|---|---|
| Largest probability difference from Python | 0.00001 | 4.4e-16 over 1,448,431 rows, both days | |
| Added time per event, median | 100 ns | **189 ns (missed)** | **195 ns (missed)** |
| Added time per event, p99 | 1 µs | 426 ns | 499 ns |
| Violations with prediction on | 0 | 0 | 0 |
| Top of book, prediction on vs. off | identical | identical (3,064,101 lines) | identical (5,712,886 lines) |

At the median, the feature update takes about 50 ns and computing the features plus the prediction
about 140 ns. The timer's own cost is about 23 ns per reading and is included: once in each step, twice in the
total. Taking it out leaves roughly 145 ns, still over the target.

**Limits.** Two test days can't show the signal is stable. The test days are now used up: any change
to the models needs new ones.

**Choices the spec left open, fixed before seeing any data:**

- The 70%-flat rule for the horizon is applied to the four stocks' training rows pooled, giving one horizon for all.
- The "full model" in the main claim is the full logistic regression, the one that runs in C++.
- The $0.003 fee is charged on both the buy and the sell. The profit check holds one position at a time.
- A prediction is made on every book event, not only on every 10th, so the latency figure is the full cost.
- Trees "clearly" beat logistic regression if validation log loss is at least 1% lower on 3 of 4 stocks,
  with intervals above 0.

## Bounded recovery: snapshots and a segmented WAL

The single-file journal replays every order since the first one on each restart, and the file
grows forever. `-d dir` replaces it with a log in a directory (`include/wal.h`):

- **Segments.** Records go into `seg-<first seq>.log` files of `--segment-records` records each, in
  the same CRC'd format as the single-file journal.
- **Compaction.** On every `--snapshot-every`th full segment, the book is saved as `snapshot.mbs`,
  covering everything before the new segment, and then the old segments are deleted. The snapshot
  is written first and replaces the old one atomically (temp file, `fsync`, `rename`, directory
  `fsync`). A crash at any step loses nothing.
- **Recovery.** Load the snapshot, delete segments it fully covers (left by a crash between the
  snapshot and the deletes), and replay the rest. At the first torn record, truncate there and
  drop anything after it. A missing segment is an error, not a silent gap.

**Snapshots are stored in an indexed file** (`ifile.c`), the Pintos project 4 inode on top of a
host file:

- **Layout.** A 4 KB inode holds 1,015 direct pointers, one indirect and one doubly indirect
  pointer, so a file can reach about 4.3 GB. Blocks are allocated as writes reach them, and holes
  read back as zeros.
- **Length after data.** `ifile_commit` fsyncs the data and pointer blocks before it writes the
  inode with the new length.
- **Stale pointers.** If the engine crashed after a pointer block reached disk but before its inode
  did, a pointer can name a block the inode never allocated. Opening the file clears those, so a
  later allocation can't end up shared by two pointers.
- **Order and checks.** Orders are saved in price-time order and re-added in that order, which keeps
  time priority. A CRC over the orders is checked before anything is loaded.

**Reads go through a clock cache** (`segcache.c`), the eviction policy of the Pintos project 3
frame table:

- **Eviction.** Each frame holds a 4 KB block of a segment. A hit sets its accessed bit. On a miss,
  the hand clears set bits and evicts the first block whose bit was already clear.
- **No write-back.** Appends write through to cached copies, so nothing is ever dirty and eviction
  never writes.
- **`J <seq>`.** Fetches any retained record by number through the cache, the way a feed
  retransmission request (SoupBinTCP/MoldUDP) replays a gap.

**Measured** (2M orders, about 400k resting at the end, `--fsync-every 1024`, defaults of 65,536
records per segment and a snapshot every 4 segments):

| | On disk | Restart |
|---|---|---|
| Single-file journal | 61 MB | 0.77 s (replays all 2M orders) |
| Segmented WAL | 6.8 MB (3 segments + snapshot) | 0.28 s (snapshot + 165k orders) |

The WAL's restart cost tracks the size of the book, while the journal's tracks the total number of
orders ever received. Running time was the same (3.2 s vs 3.8 s through the CLI, within noise).

**Checks:**

- **Unit tests:**
  - the indexed file grows through all three pointer levels with holes, uncommitted growth is
    invisible after a reopen, stale pointers are cleared, and a bad inode is rejected;
  - snapshots keep time priority, catch a flipped bit, and refuse a book with a smaller price range;
  - the clock gives a second chance in the right order;
  - recovery works after a crash mid-compaction (a covered segment plus a half-written
    `snapshot.mbs.tmp`), after a torn tail, and with a missing segment.
- **WAL crash-recovery fuzzing.** Runs use tiny segments (1–300 records), frequent snapshots, a
  cache of 1–8 blocks, and `J` requests mixed into the flow. Each run tears the newest segment at a
  random byte and restarts. A ~20-line Python model of the segment rolls predicts which records
  are still retained. 75 of the 300 fuzz runs; 0 failures on macOS and on Linux under ASan.
- **The fuzzer catches planted bugs:**
  - dropping the last order when loading a snapshot: 10 of 80 runs fail;
  - compacting on the wrong segment: 15 of 80;
  - skipping the top price level when walking the book: 4 of 80;
  - not extending a cached block on write-through: caught, but only after `J` requests were biased
    toward recent records. Uniform requests mostly hit compacted records and missed it.

## OS concepts used

| Concept | Where |
|---|---|
| Intrusive lists, slab-style allocation | `list.h`, `pool.c` |
| Demand paging and page faults | Pre-faulting in `idmap.c`, measured above |
| Journaling, transaction checksums, crash consistency | `journal.c`, crash-recovery fuzzing |
| Durability vs. performance (`fsync`, group commit) | `--fsync-every`, measured above |
| Indexed inode with direct, indirect and doubly indirect blocks; file growth; holes | `ifile.c` (Pintos project 4) |
| Crash-consistent metadata ordering (data before length, atomic rename, directory `fsync`) | `ifile_commit`, `snapshot_save`, WAL compaction |
| Clock / second-chance page replacement | `segcache.c` (Pintos project 3 frame table) |
| Lock ordering for deadlock freedom | `BookLocks` (Pintos project 3, design doc B5) |
| Writer count with deny-write, condition variables | `ApplyGate` (Pintos project 4 `inode_deny_write`) |
| Lock-free SPSC queue, acquire/release ordering, cache-line padding | `spsc_ring.hpp` |

## Limitations and next steps

- The matching engine itself is single-threaded; only ITCH replay runs in parallel, and that is
  parser-bound (above).
- ITCH-replay snapshots save the engine's books but not the replayer's side table of
  off-grid and above-cap orders, so they are consistency checks, not a restart point for replay.
- The WAL's compaction runs on the matching thread, so a snapshot of a large book pauses matching
  while it is written.
- On macOS, `fsync` only reaches the drive's cache; true power-loss durability needs `fcntl(F_FULLFSYNC)`.
- Finding the next best price after a level empties scans tick by tick (fast when the book is
  dense near the top, slow if it's sparse). A bitmap of non-empty levels would bound this.
- No order modify/replace, IOC/FOK order types, or self-trade prevention yet.
