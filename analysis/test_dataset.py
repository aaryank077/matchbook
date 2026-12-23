"""Hand-worked checks of labels and the profit simulation: python3 analysis/test_dataset.py"""
import numpy as np

import dataset as ds


def make(events, bids, asks):
    r = np.zeros(len(events), ds.ROW)
    r["event"], r["bid"], r["ask"] = events, bids, asks
    return r


def test_labels():
    # Event 40 is missing (an empty side), so the rows 20 events before it have no label.
    r = make([10, 20, 30, 50, 60, 70], [100, 100, 100, 101, 100, 99], [102, 102, 103, 101, 102, 102])
    d = ds.label(r, 20)
    assert d.event.tolist() == [10, 30, 50]
    # mids: 101 -> 101.5 up; 101.5 -> 101 down; 101 -> 100.5 down
    assert d.y.tolist() == [ds.UP, ds.DOWN, ds.DOWN]
    delayed = ds.label(r, 20, delay=10)
    assert delayed.event.tolist() == [20]  # move from event 30 to event 50
    assert delayed.y.tolist() == [ds.DOWN] and delayed.entry.tolist() == [[100, 103]]


def test_profit():
    d = ds.label(make([10, 20, 30, 40], [100, 100, 103, 90], [102, 102, 104, 91]), 20)
    p = np.array([[0.1, 0.2, 0.7], [0.7, 0.2, 0.1]])
    t = ds.simulate(d, p, 0.5, 20)
    # Event 20's sell signal is skipped: the buy from event 10 is still open.
    assert t["before_costs"].tolist() == [2.5]  # mid 101 -> 103.5
    assert t["after_spread"].tolist() == [1.0]  # buy 102, sell 103
    np.testing.assert_allclose(t["after_fees"], [0.4])
    t = ds.simulate(d, p[::-1], 0.5, 20)
    assert t["after_spread"].tolist() == [100 - 104]  # sell 100, buy back at 104


def test_bootstrap_totals():
    sums = ds.block_sums(np.array([1.0, 2.0, 3.0]), np.array([7, 7, 9]))
    assert sums.tolist() == [[3.0], [3.0]]
    assert (ds.resampled_totals(sums) == 6).all()


if __name__ == "__main__":
    for name, f in list(globals().items()):
        if name.startswith("test_"):
            f()
            print(f"ok {name}")
