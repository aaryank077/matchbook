"""Independent Python version of the 13 features in cpp/features/features.hpp.

It rebuilds the books with tools/itch_book_reference.py (no shared code with
the C++ decoder or engine), keeps each stock's whole history in plain lists,
and computes every window from scratch as a direct sum. There are no running
totals, so it can't share a rolling-window bug with the C++.

    python3 tools/features_reference.py --symbols TWTR,GILD --from 09:30 FILE --compare build/rows

--cut-check BINARY also tests for leakage: it ends the file at several points,
reruns the C++ row writer, and requires the rows to be an exact prefix of the
full run's. --model and --predictions check C++ probabilities against a direct
evaluation of the weights. Standard library only.
"""
from __future__ import annotations

import argparse
import json
import math
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from itch_book_reference import Book, replay  # noqa: E402

NAMES = [
    "spread_cents", "queue_imbalance", "imbalance_5c", "weighted_mid_minus_mid", "ofi_10", "ofi_50", "ofi_200",
    "signed_trades_50", "mid_change_50", "mid_change_200", "mid_moves_200", "log_time_50", "minutes_since_open",
]
ROW = struct.Struct("<QQii13d")
PREDICTION = struct.Struct("<Qddd")
TOLERANCE = 1e-11  # relative; the two versions round in different orders


@dataclass
class History:
    """State after each event; index 0 is before the first one."""

    ts: list[int] = field(default_factory=lambda: [0])
    tops: list[tuple[int, int, int, int]] = field(default_factory=lambda: [(0, 0, 0, 0)])
    mids: list[float | None] = field(default_factory=lambda: [None])
    trades: list[int] = field(default_factory=lambda: [0])

    def append(self, ts: int, book: Book) -> None:
        bid, _, ask, _ = top = book.top()
        self.ts.append(ts)
        self.tops.append(top)
        self.mids.append((bid + ask) / 2 if bid and ask else self.mids[-1])
        self.trades.append(book.signed_trade)

    def flow(self, i: int) -> int:
        (pb0, qb0, pa0, qa0), (pb1, qb1, pa1, qa1) = self.tops[i - 1], self.tops[i]
        pa0, pa1 = pa0 or math.inf, pa1 or math.inf
        return (pb1 >= pb0) * qb1 - (pb1 <= pb0) * qb0 - (pa1 <= pa0) * qa1 + (pa1 >= pa0) * qa0

    def ofi(self, window: int) -> float:
        n = len(self.ts) - 1
        events = range(n - window + 1, n + 1)
        mean_depth = sum((self.tops[i][1] + self.tops[i][3]) / 2 for i in events) / window
        return sum(self.flow(i) for i in events) / mean_depth if mean_depth else 0.0

    def features(self, book: Book) -> list[float]:
        n = len(self.ts) - 1
        bid, bid_qty, ask, ask_qty = self.tops[n]
        near_bid = sum(q for p, q in book.levels["B"].items() if bid - 5 < p <= bid)
        near_ask = sum(q for p, q in book.levels["S"].items() if ask <= p < ask + 5)
        recent = self.mids[n - 200 :]
        return [
            ask - bid,
            (bid_qty - ask_qty) / (bid_qty + ask_qty),
            (near_bid - near_ask) / (near_bid + near_ask),
            # Relative to the bid, which avoids cancelling two large prices.
            (ask - bid) * bid_qty / (bid_qty + ask_qty) - (ask - bid) / 2,
            self.ofi(10),
            self.ofi(50),
            self.ofi(200),
            sum(self.trades[n - 49 :]),
            self.mids[n] - self.mids[n - 50],
            self.mids[n] - self.mids[n - 200],
            sum(a != b for a, b in zip(recent, recent[1:])),
            math.log(self.ts[n] - self.ts[n - 50] + 1),
            (self.ts[n] / 1e9 - 34200) / 60,
        ]


def reference_rows(buf: bytes, symbols: set[str], start: int, end: int, max_cents: int = 200_000):
    """Yields (symbol, timestamp, event, bid, ask, features) for each row."""
    histories: dict[str, History] = {}
    for ts, book in replay(buf, symbols, max_cents):
        h = histories.setdefault(book.symbol, History())
        h.append(ts, book)
        n = len(h.ts) - 1
        bid, _, ask, _ = h.tops[n]
        if n % 10 or not start <= ts < end or not bid or not ask or n <= 200 or h.mids[n - 200] is None:
            continue
        yield book.symbol, ts, n, bid, ask, h.features(book)


def read_records(path: Path, magic: bytes, record: struct.Struct) -> list[tuple]:
    data = path.read_bytes()
    if data[:8] != magic:
        raise SystemExit(f"{path}: bad magic {data[:8]!r}")
    return list(record.iter_unpack(data[8:]))


def close(a: float, b: float) -> bool:
    return math.isclose(a, b, rel_tol=TOLERANCE, abs_tol=TOLERANCE)


def compare_rows(ours: dict[str, list[tuple]], directory: Path) -> int:
    bad = 0
    for symbol, rows in sorted(ours.items()):
        theirs = read_records(directory / f"{symbol}.rows", b"MBROWS01", ROW)
        wrong = 0
        for (ts, n, bid, ask, x), other in zip(rows, theirs):
            diffs = [f"{name} {a!r} vs {b!r}" for name, a, b in zip(NAMES, x, other[4:]) if not close(a, b)]
            if (ts, n, bid, ask) != other[:4]:
                diffs.insert(0, f"key {(ts, n, bid, ask)} vs {other[:4]}")
            if diffs:
                wrong += 1
                if wrong <= 3:
                    print(f"{symbol} event {n}: reference vs C++: {'; '.join(diffs)}")
        extra = abs(len(rows) - len(theirs))
        print(f"{symbol}: {len(rows)} reference rows, {len(theirs)} C++ rows, {wrong} mismatches")
        bad += wrong + extra + (not rows)
    return bad


def message_ends(buf: bytes) -> list[int]:
    ends, off = [], 0
    while off < len(buf):
        off += 2 + int.from_bytes(buf[off : off + 2], "big")
        ends.append(off)
    return ends


def cut_check(buf: bytes, directory: Path, binary: str, args: argparse.Namespace) -> int:
    """Every row written before the cut must be byte-identical to the full run's."""
    ends = message_ends(buf)
    symbols = args.symbols.split(",")
    full = {s: (directory / f"{s}.rows").read_bytes() for s in symbols}
    bad = compared = 0
    fractions = (0.80, 0.85, 0.90, 0.95, 0.99, 0.9999)
    for fraction in fractions:
        with tempfile.TemporaryDirectory() as tmp:
            cut = Path(tmp) / "cut.itch"
            cut.write_bytes(buf[: ends[int(len(ends) * fraction) - 1]])
            subprocess.run(
                [binary, "--symbols", args.symbols, "--from", args.start, "--to", args.end, "--out", tmp, str(cut)],
                check=True, stdout=subprocess.DEVNULL)
            # What the cut file should hold, counted without the C++.
            expected = {s: 0 for s in symbols}
            for s, *_ in reference_rows(cut.read_bytes(), set(symbols), clock(args.start), clock(args.end)):
                expected[s] += 1
            for s in symbols:
                part = (Path(tmp) / f"{s}.rows").read_bytes()
                rows = (len(part) - 8) // ROW.size
                compared += rows
                if rows != expected[s] or not full[s].startswith(part):
                    bad += 1
                    print(f"{s}: rows differ when the file ends at {fraction:.2%} of its messages")
    print(f"cut-the-file: {compared} rows from {len(fractions)} cuts, {bad} differences")
    return bad + (compared == 0)


def compare_predictions(ours: dict[str, list[tuple]], model_path: str, directory: Path) -> int:
    models = json.loads(Path(model_path).read_text())["models"]
    worst, count, bad = 0.0, 0, 0
    for symbol, rows in ours.items():
        m = models[symbol]
        theirs = read_records(directory / f"{symbol}.pred", b"MBPRED01", PREDICTION)
        bad += abs(len(rows) - len(theirs))
        for (_, n, _, _, x), (event, *p) in zip(rows, theirs):
            scores = [
                b + math.fsum(w * (v - mu) / s for w, v, mu, s in zip(ws, x, m["mean"], m["scale"]))
                for ws, b in zip(m["weights"], m["intercept"])
            ]
            total = sum(math.exp(s) for s in scores)
            worst = max(worst, *(abs(math.exp(s) / total - q) for s, q in zip(scores, p)))
            bad += event != n
            count += 1
    print(f"predictions: {count} rows, largest probability difference {worst:.2e}, {bad} misaligned")
    return bad + (not worst <= 1e-5) + (count == 0)


def clock(hhmm: str) -> int:
    h, m = hhmm.split(":")
    return (int(h) * 3600 + int(m) * 60) * 10**9


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("file")
    ap.add_argument("--symbols", required=True)
    ap.add_argument("--from", dest="start", default="09:45")
    ap.add_argument("--to", dest="end", default="15:45")
    ap.add_argument("--compare", type=Path, required=True, help="directory of itch_features output")
    ap.add_argument("--cut-check", metavar="BINARY", help="itch_features binary to rerun on truncated input")
    ap.add_argument("--model", help="weights JSON for --predictions")
    ap.add_argument("--predictions", type=Path, help="directory of itch_replay --predictions output")
    args = ap.parse_args()

    buf = Path(args.file).read_bytes()
    ours: dict[str, list[tuple]] = {s: [] for s in args.symbols.split(",")}
    for symbol, *row in reference_rows(buf, set(ours), clock(args.start), clock(args.end)):
        ours[symbol].append(tuple(row))
    bad = compare_rows(ours, args.compare)
    if args.cut_check:
        bad += cut_check(buf, args.compare, args.cut_check, args)
    if args.predictions:
        bad += compare_predictions(ours, args.model, args.predictions)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
