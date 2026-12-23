"""Loads itch_features rows and builds labels. Shared by train.py and evaluate.py."""
from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path

import numpy as np

SYMBOLS = ["AAPL", "MSFT", "AMD", "QQQ"]
TRAIN_DAYS = ["2019-01-30", "2019-03-27", "2019-07-30", "2019-08-30", "2019-10-18"]
VALIDATION_DAY = "2019-10-30"
TEST_DAYS = ["2019-12-30", "2020-01-30"]

FEATURES = [
    "spread_cents", "queue_imbalance", "imbalance_5c", "weighted_mid_minus_mid", "ofi_10", "ofi_50", "ofi_200",
    "signed_trades_50", "mid_change_50", "mid_change_200", "mid_moves_200", "log_time_50", "minutes_since_open",
]
QUEUE_IMBALANCE = FEATURES.index("queue_imbalance")
DOWN, FLAT, UP = 0, 1, 2
CLASSES = ["down", "flat", "up"]
ROW_EVERY = 10  # events between rows
BLOCK_NS = 15 * 60 * 10**9

ROW = np.dtype([("ts", "<u8"), ("event", "<u8"), ("bid", "<i4"), ("ask", "<i4"), ("x", "<f8", (len(FEATURES),))])


def load_rows(data: Path, day: str, symbol: str) -> np.ndarray:
    path = data / day / f"{symbol}.rows"
    with open(path, "rb") as f:
        if f.read(8) != b"MBROWS01":
            raise ValueError(f"{path}: not a feature row file")
        return np.fromfile(f, dtype=ROW)


@dataclass
class Labelled:
    """Rows that have a label, with the quotes their label was measured between."""

    x: np.ndarray
    y: np.ndarray
    event: np.ndarray
    block: np.ndarray  # which 15-minute block of its own day the row is in
    entry: np.ndarray  # (n, 2) bid and ask where the move starts, cents
    exit: np.ndarray  # (n, 2) bid and ask `horizon` events later


def label(rows: np.ndarray, horizon: int, delay: int = 0) -> Labelled:
    """Direction of the mid from `delay` to `delay + horizon` events after each row.

    Rows are matched by event number, not position, because rows with an empty
    side are missing. A row whose window ends after the last row (15:45) or on
    a missing row has no label and is dropped.
    """
    assert horizon % ROW_EVERY == 0 and delay % ROW_EVERY == 0
    events = rows["event"]
    last = len(rows) - 1

    def find(offset: int) -> tuple[np.ndarray, np.ndarray]:
        want = events + np.uint64(offset)
        i = np.minimum(np.searchsorted(events, want), last)
        return i, events[i] == want

    start, ok0 = find(delay)
    end, ok1 = find(delay + horizon)
    keep = ok0 & ok1
    start, end = start[keep], end[keep]
    mid2 = rows["bid"].astype(np.int64) + rows["ask"]  # bid + ask: exact
    quotes = np.stack([rows["bid"], rows["ask"]], axis=1).astype(np.int64)
    return Labelled(
        x=rows["x"][keep],
        y=(np.sign(mid2[end] - mid2[start]) + 1).astype(np.int8),
        event=events[keep],
        block=(rows["ts"][keep] // BLOCK_NS).astype(np.int64),
        entry=quotes[start],
        exit=quotes[end],
    )


def row_losses(p: np.ndarray, y: np.ndarray) -> np.ndarray:
    return -np.log(np.clip(p[np.arange(len(y)), y], 1e-15, None))


def log_loss(p: np.ndarray, y: np.ndarray) -> float:
    return float(row_losses(p, y).mean())


def block_sums(values: np.ndarray, block: np.ndarray) -> np.ndarray:
    """Sums `values` (n,) or (n, k) within each block; returns (blocks, k)."""
    _, index = np.unique(block, return_inverse=True)
    values = values.reshape(len(values), -1).astype(float)
    return np.stack([np.bincount(index, weights=v) for v in values.T], axis=1)


def resampled_totals(sums: np.ndarray, samples: int = 4000, seed: int = 0) -> np.ndarray:
    """Totals over blocks drawn with replacement: (samples, k)."""
    n = len(sums)
    draws = np.random.default_rng(seed).multinomial(n, np.full(n, 1 / n), size=samples)
    return draws @ sums


def interval(values: np.ndarray) -> list[float]:
    return [float(v) for v in np.nanpercentile(values, [2.5, 97.5])]


def improvement(base: np.ndarray, better: np.ndarray, y: np.ndarray, block: np.ndarray) -> dict:
    """How much lower `better`'s log loss is than `base`'s, in %, with a block-bootstrap 95% interval."""
    a, b = row_losses(base, y), row_losses(better, y)
    totals = resampled_totals(block_sums(np.stack([a, b], axis=1), block))
    return {
        "percent": float(100 * (1 - b.sum() / a.sum())),
        "interval": interval(100 * (1 - totals[:, 1] / totals[:, 0])),
    }


# ---- profit check ---------------------------------------------------------

FEE_CENTS_PER_SHARE = 0.3  # $0.003, charged on both the buy and the sell


def simulate(d: Labelled, p: np.ndarray, threshold: float, horizon: int) -> dict[str, np.ndarray]:
    """One share per signal, holding one position at a time for `horizon` events.

    Returns cents per share for each trade: mid to mid, then crossing the
    spread both ways, then also paying the fee on both legs.
    """
    signal = p[:, UP] - p[:, DOWN]
    candidates = np.flatnonzero(np.abs(signal) >= threshold)
    taken, free_at = [], 0
    for i, event in zip(candidates, d.event[candidates].tolist()):
        if event >= free_at:
            taken.append(i)
            free_at = event + horizon
    i = np.array(taken, dtype=int)
    long = signal[i] > 0
    (bid0, ask0), (bid1, ask1) = d.entry[i].T, d.exit[i].T
    before = np.where(long, 1, -1) * (bid1 + ask1 - bid0 - ask0) / 2
    after_spread = np.where(long, bid1 - ask0, bid0 - ask1).astype(float)
    return {
        "before_costs": before,
        "after_spread": after_spread,
        "after_fees": after_spread - 2 * FEE_CENTS_PER_SHARE,
        "block": d.block[i],
    }
