"""Trains and freezes the models. Never reads a test day.

    python3 analysis/train.py --data data --out models

Order of decisions, each on the days the spec allows:
  1. Horizon: the shortest of 50, 100 and 200 events with at most 70% flat
     training rows, pooled over the four stocks. Training days only.
  2. L2 penalty per stock, trading threshold per stock and LightGBM's number
     of trees: validation day.
  3. Leakage checks (shuffled labels, delayed labels): validation day.

Writes logistic.json (the weights the C++ uses), lightgbm-<SYMBOL>.txt and
validation.json (every choice and score), plus neural-net.json if a net was
tried and beat the trees. Commit these before evaluate.py.
"""
from __future__ import annotations

import argparse
import json
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import lightgbm as lgb
import numpy as np

import dataset as ds
from models import Logistic, NeuralNet, constant, fit_trees

HORIZONS = [50, 100, 200]
MAX_FLAT = 0.70
PENALTIES = [1e-6, 1e-5, 1e-4, 1e-3, 1e-2, 1e-1, 1, 10]
DELAY = 10
SHUFFLES = 10
MIN_TRADES = 200  # a threshold must trade at least this often on validation
# A small neural net is tried only if trees beat the full logistic regression
# by this much, with an interval above 0, on at least 3 stocks.
CLEAR_WIN_PERCENT = 1.0


def training_set(data: Path, symbol: str, horizon: int, delay: int = 0) -> tuple[np.ndarray, np.ndarray]:
    days = [ds.label(ds.load_rows(data, day, symbol), horizon, delay) for day in ds.TRAIN_DAYS]
    return np.concatenate([d.x for d in days]), np.concatenate([d.y for d in days])


def flat_shares(data: Path, symbol: str) -> dict[int, tuple[int, int]]:
    """horizon -> (flat rows, rows) over the training days."""
    out = {h: (0, 0) for h in HORIZONS}
    for day in ds.TRAIN_DAYS:
        rows = ds.load_rows(data, day, symbol)
        for h in HORIZONS:
            y = ds.label(rows, h).y
            out[h] = (out[h][0] + int((y == ds.FLAT).sum()), out[h][1] + len(y))
    return out


def choose_horizon(shares: dict[str, dict[int, tuple[int, int]]]) -> int:
    for h in HORIZONS:
        flat, n = (sum(s[h][i] for s in shares.values()) for i in (0, 1))
        if flat / n <= MAX_FLAT:
            return h
    return HORIZONS[-1]


def choose_threshold(d: ds.Labelled, p: np.ndarray, horizon: int) -> dict:
    """The |P(up) - P(down)| cutoff with the best mean profit after all costs."""
    signal = np.abs(p[:, ds.UP] - p[:, ds.DOWN])
    best = None
    for q in [0, 0.25, 0.5, 0.75, 0.9, 0.95, 0.98, 0.99, 0.995, 0.998, 0.999]:
        threshold = float(np.quantile(signal, q))
        trades = ds.simulate(d, p, threshold, horizon)
        n = len(trades["after_fees"])
        if n < MIN_TRADES:
            continue
        mean = float(trades["after_fees"].mean())
        if best is None or mean > best["after_fees_cents"]:
            best = {"threshold": threshold, "quantile": q, "trades": n, "after_fees_cents": mean}
    if best is None:
        raise SystemExit("too few validation trades to choose a threshold")
    return best


def edges(train, val: ds.Labelled, penalty: float) -> dict:
    """Validation improvement of the two logistic models, fitted on `train`."""
    x, y = train
    freq = constant(np.bincount(y, minlength=3) / len(y), len(val.y))
    one = Logistic.fit(x, y, [ds.QUEUE_IMBALANCE], 1e-6).predict(val.x)
    full = Logistic.fit(x, y, list(range(13)), penalty).predict(val.x)
    return {
        "queue_imbalance_vs_frequencies": ds.improvement(freq, one, val.y, val.block),
        "full_vs_frequencies": ds.improvement(freq, full, val.y, val.block),
        "full_vs_queue_imbalance": ds.improvement(one, full, val.y, val.block),
    }


def shuffled_edge(x: np.ndarray, y: np.ndarray, val: ds.Labelled, penalty: float) -> dict:
    """Validation improvement over class frequencies of models fitted on shuffled labels.

    One shuffle can come out slightly ahead or behind by luck, so this repeats
    it. A leak would make the average reliably positive.
    """
    base = ds.log_loss(constant(np.bincount(y, minlength=3) / len(y), len(val.y)), val.y)
    rng = np.random.default_rng(1)
    gains = [
        100 * (1 - ds.log_loss(Logistic.fit(x, rng.permutation(y), list(range(13)), penalty).predict(val.x), val.y) / base)
        for _ in range(SHUFFLES)
    ]
    mean, error = float(np.mean(gains)), float(np.std(gains, ddof=1) / SHUFFLES**0.5)
    return {"percent": mean, "standard_error": error, "leak": mean > 4 * error}


def train_symbol(data: Path, out: Path, symbol: str, horizon: int) -> dict:
    x, y = training_set(data, symbol, horizon)
    val_rows = ds.load_rows(data, ds.VALIDATION_DAY, symbol)
    val = ds.label(val_rows, horizon)
    frequencies = np.bincount(y, minlength=3) / len(y)

    p = {"frequencies": constant(frequencies, len(val.y))}
    baseline = Logistic.fit(x, y, [ds.QUEUE_IMBALANCE], 1e-6)
    p["queue_imbalance"] = baseline.predict(val.x)
    candidates = []
    for penalty in PENALTIES:
        m = Logistic.fit(x, y, list(range(13)), penalty)
        candidates.append((ds.log_loss(m.predict(val.x), val.y), penalty, m))
    _, penalty, full = min(candidates, key=lambda c: c[0])
    p["logistic"] = full.predict(val.x)
    trees = fit_trees(x, y, val.x, val.y, threads=1)
    trees.save_model(out / f"lightgbm-{symbol}.txt", num_iteration=trees.best_iteration)
    p["lightgbm"] = trees.predict(val.x, num_iteration=trees.best_iteration)

    result = {
        "training_rows": len(y),
        "validation_rows": len(val.y),
        "class_frequencies": frequencies.tolist(),
        "penalty": penalty,
        "penalty_grid": {str(pen): loss for loss, pen, _ in candidates},
        "trees": trees.best_iteration,
        "log_loss": {k: ds.log_loss(v, val.y) for k, v in p.items()},
        "improvement": {
            "queue_imbalance_vs_frequencies": ds.improvement(p["frequencies"], p["queue_imbalance"], val.y, val.block),
            "logistic_vs_queue_imbalance": ds.improvement(p["queue_imbalance"], p["logistic"], val.y, val.block),
            "lightgbm_vs_logistic": ds.improvement(p["logistic"], p["lightgbm"], val.y, val.block),
        },
        "trading": choose_threshold(val, p["logistic"], horizon),
        "shuffled_labels_vs_frequencies": shuffled_edge(x, y, val, penalty),
        "delay_check": {
            "normal": edges((x, y), val, penalty),
            "delayed": edges(
                training_set(data, symbol, horizon, DELAY), ds.label(val_rows, horizon, DELAY), penalty),
        },
    }
    return {"logistic": full.to_json(), "baseline": baseline.to_json(), "result": result}


def train_net(data: Path, out: Path, symbol: str, horizon: int) -> dict:
    x, y = training_set(data, symbol, horizon)
    val = ds.label(ds.load_rows(data, ds.VALIDATION_DAY, symbol), horizon)
    net, epoch = NeuralNet.fit(x, y, val.x, val.y)
    p = net.predict(val.x)
    trees = lgb.Booster(model_file=out / f"lightgbm-{symbol}.txt").predict(val.x)
    return {"net": net.to_json(), "epochs": epoch, "log_loss": ds.log_loss(p, val.y),
            "vs_lightgbm": ds.improvement(trees, p, val.y, val.block)}


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--data", type=Path, default=Path("data"))
    ap.add_argument("--out", type=Path, default=Path("models"))
    ap.add_argument("--jobs", type=int, default=4)
    args = ap.parse_args()
    if (args.out / "test.json").exists():
        raise SystemExit(f"{args.out}/test.json exists: the test days have been scored, so the models are final")
    args.out.mkdir(parents=True, exist_ok=True)

    with ProcessPoolExecutor(args.jobs) as pool:
        shares = dict(zip(ds.SYMBOLS, pool.map(flat_shares, [args.data] * 4, ds.SYMBOLS)))
        horizon = choose_horizon(shares)
        flat = {s: {h: round(f / n, 4) for h, (f, n) in v.items()} for s, v in shares.items()}
        flat["pooled"] = {
            h: round(sum(v[h][0] for v in shares.values()) / sum(v[h][1] for v in shares.values()), 4) for h in HORIZONS}
        print(f"flat share of training rows by horizon: {flat}\nhorizon: {horizon} events", flush=True)
        jobs = {s: pool.submit(train_symbol, args.data, args.out, s, horizon) for s in ds.SYMBOLS}
        done = {s: j.result() for s, j in jobs.items()}
    results = {s: d["result"] for s, d in done.items()}
    wins = [
        s for s, r in results.items()
        if r["improvement"]["lightgbm_vs_logistic"]["percent"] >= CLEAR_WIN_PERCENT
        and r["improvement"]["lightgbm_vs_logistic"]["interval"][0] > 0
    ]
    leaks = [s for s, r in results.items() if r["shuffled_labels_vs_frequencies"]["leak"]]
    net_path = args.out / "neural-net.json"
    net_path.unlink(missing_ok=True)
    if len(wins) >= 3:
        with ProcessPoolExecutor(args.jobs) as pool:
            jobs = {s: pool.submit(train_net, args.data, args.out, s, horizon) for s in ds.SYMBOLS}
            nets = {s: j.result() for s, j in jobs.items()}
        # It has to beat the trees to be kept. Only stocks where it does are scored on the test days.
        kept = {s: n.pop("net") for s, n in nets.items()}
        kept = {s: net for s, net in kept.items() if nets[s]["vs_lightgbm"]["percent"] > 0}
        for s, n in nets.items():
            results[s]["neural_net"] = n | {"kept": s in kept}
        if kept:
            net_path.write_text(json.dumps(kept) + "\n")

    (args.out / "logistic.json").write_text(json.dumps(
        {"horizon": horizon, "models": {s: d["logistic"] for s, d in done.items()},
         "baselines": {s: d["baseline"] for s, d in done.items()}}, indent=1) + "\n")
    (args.out / "validation.json").write_text(json.dumps(
        {"horizon": horizon, "flat_share": flat, "lightgbm_clearly_better_on": wins, "symbols": results},
        indent=1) + "\n")
    for s, r in results.items():
        print(f"\n{s}: {r['training_rows']:,} training rows, penalty {r['penalty']}, {r['trees']} trees")
        for k, v in r["log_loss"].items():
            print(f"  {k:16} {v:.5f}")
        for k, v in r["improvement"].items():
            print(f"  {k}: {v['percent']:.2f}% [{v['interval'][0]:.2f}, {v['interval'][1]:.2f}]")
        e = r["shuffled_labels_vs_frequencies"]
        print(f"  shuffled labels vs frequencies {e['percent']:.4f}% (standard error {e['standard_error']:.4f})")
        for name, e in r["delay_check"].items():
            print(f"  {name:8} full vs frequencies {e['full_vs_frequencies']['percent']:.3f}%, "
                  f"full vs queue imbalance {e['full_vs_queue_imbalance']['percent']:.3f}%")
        print(f"  trading {r['trading']}")
        if "neural_net" in r:
            print(f"  neural net {r['neural_net']}")
    print(f"\nLightGBM clearly better on: {wins or 'none'}")
    if leaks:
        raise SystemExit(f"LEAK: a model trained on shuffled labels beat class frequencies on {leaks}")


if __name__ == "__main__":
    main()
