"""Scores the frozen models on the two test days, once.

    python3 analysis/evaluate.py --data data --models models

Refuses to run if models/test.json already exists, or if the model files
aren't committed unchanged in git. Also compares the C++ probabilities
(data/<day>/<SYMBOL>.pred from itch_replay --predictions) with Python's on
every test row, before looking at any label.
"""
from __future__ import annotations

import argparse
import json
import subprocess
from pathlib import Path

import lightgbm as lgb
import numpy as np

import dataset as ds
from models import Logistic, NeuralNet, constant

PREDICTION = np.dtype([("event", "<u8"), ("p", "<f8", (3,))])
MODELS = ["frequencies", "queue_imbalance", "logistic", "lightgbm"]
CLAIM_STOCKS = 3  # of 4, on both days


def frozen_commit(models: Path) -> str:
    def git(*args: str) -> str:
        return subprocess.run(["git", "-C", str(models), *args], check=True, capture_output=True, text=True).stdout

    files = ["logistic.json", "validation.json", *(f"lightgbm-{s}.txt" for s in ds.SYMBOLS)]
    if (models / "neural-net.json").exists():
        files.append("neural-net.json")
    if len(git("ls-files", "--", *files).split()) != len(files):
        raise SystemExit("model files aren't in git; commit them before scoring the test days")
    if git("status", "--porcelain", "--", *files).strip():
        raise SystemExit("model files have uncommitted changes; commit them before scoring the test days")
    return git("log", "-1", "--format=%h", "--", *files).strip()


def cpp_difference(path: Path, rows: np.ndarray, p: np.ndarray) -> float:
    with open(path, "rb") as f:
        if f.read(8) != b"MBPRED01":
            raise SystemExit(f"{path}: not a prediction file")
        theirs = np.fromfile(f, dtype=PREDICTION)
    if len(theirs) != len(rows) or (theirs["event"] != rows["event"]).any():
        raise SystemExit(f"{path}: predictions and feature rows are for different events")
    return float(np.abs(theirs["p"] - p).max())


def macro_f1(confusion: np.ndarray) -> np.ndarray:
    """confusion: (..., 3, 3), indexed [true, predicted]."""
    hit = np.diagonal(confusion, axis1=-2, axis2=-1)
    total = confusion.sum(axis=-1) + confusion.sum(axis=-2)
    return np.where(total > 0, 2 * hit / np.maximum(total, 1), 0).mean(axis=-1)


def score(p: np.ndarray, d: ds.Labelled) -> dict:
    losses = ds.row_losses(p, d.y)
    onehot = np.zeros((len(d.y), 9))
    onehot[np.arange(len(d.y)), d.y * 3 + p.argmax(axis=1)] = 1
    sums = ds.block_sums(np.column_stack([losses, np.ones(len(d.y)), onehot]), d.block)
    boot = ds.resampled_totals(sums)
    return {
        "log_loss": float(losses.mean()),
        "log_loss_interval": ds.interval(boot[:, 0] / boot[:, 1]),
        "macro_f1": float(macro_f1(sums.sum(axis=0)[2:].reshape(3, 3))),
        "macro_f1_interval": ds.interval(macro_f1(boot[:, 2:].reshape(-1, 3, 3))),
    }


def calibration(p: np.ndarray, y: np.ndarray, bins: int = 10) -> dict:
    """Mean predicted probability and observed frequency in equal-count bins."""
    out = {}
    for c in (ds.DOWN, ds.UP):
        order = np.argsort(p[:, c], kind="stable")
        out[ds.CLASSES[c]] = [
            [float(p[i, c].mean()), float((y[i] == c).mean())] for i in np.array_split(order, bins)]
    return out


def profit(d: ds.Labelled, p: np.ndarray, threshold: float, horizon: int) -> dict:
    t = ds.simulate(d, p, threshold, horizon)
    n = len(t["block"])
    out: dict = {"trades": n}
    if n == 0:
        return out
    keys = ["before_costs", "after_spread", "after_fees"]
    sums = ds.block_sums(np.column_stack([*(t[k] for k in keys), np.ones(n)]), t["block"])
    boot = ds.resampled_totals(sums)
    for i, k in enumerate(keys):
        out[k] = {"cents_per_share": float(t[k].mean()), "interval": ds.interval(boot[:, i] / boot[:, 3])}
    return out


def plot_calibration(results: dict, path: Path) -> None:
    import matplotlib

    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    ink, muted, surface = "#191919", "#666666", "#ffffff"
    colors = {"down": "#f47230", "up": "#257de0"}
    fig, axes = plt.subplots(2, 4, figsize=(12, 6.4), facecolor=surface, constrained_layout=True)
    for row, day in zip(axes, ds.TEST_DAYS):
        for ax, symbol in zip(row, ds.SYMBOLS):
            curves = results[day][symbol]["calibration"]
            top = 1.08 * max(max(pt) for c in curves.values() for pt in c)
            ax.plot([0, top], [0, top], color="#9c9c9c", linewidth=1, zorder=1)
            for (name, points), marker in zip(curves.items(), "os"):
                ax.plot(*zip(*points), color=colors[name], linewidth=2, marker=marker, markersize=6,
                        markeredgecolor=surface, markeredgewidth=1, label=f"P({name})")
            ax.set(xlim=(0, top), ylim=(0, top), facecolor=surface, aspect="equal")
            ax.set_title(f"{symbol}, {day}", fontsize=10, color=ink, loc="left")
            ax.grid(color="#e6e6e6", linewidth=0.6)
            ax.set_axisbelow(True)
            ax.tick_params(colors=muted, labelsize=8, length=0)
            for side in ax.spines.values():
                side.set_visible(False)
    fig.supxlabel("predicted probability (mean of each tenth of rows)", fontsize=10, color=muted)
    fig.supylabel("how often it happened", fontsize=10, color=muted)
    fig.suptitle("Logistic regression calibration on the test days (grey line: perfect)", fontsize=12, color=ink)
    fig.legend(*axes[0, 0].get_legend_handles_labels(), loc="upper right", ncols=2, frameon=False, labelcolor=ink)
    fig.savefig(path, dpi=160, facecolor=surface)


def markdown(result: dict) -> str:
    def ci(v: list[float], f: str) -> str:
        return f"[{v[0]:{f}}, {v[1]:{f}}]"

    out = ["| Day | Stock | Rows | Class freq. | Queue imb. | Logistic | LightGBM | Logistic vs. queue imb. (95% interval) | Macro F1, queue imb. → logistic |",
           "|---|---|---|---|---|---|---|---|---|"]
    for day, stocks in result["days"].items():
        for s, r in stocks.items():
            m, i = r["models"], r["logistic_vs_queue_imbalance"]
            out.append(f"| {day} | {s} | {r['rows']:,} | " + " | ".join(f"{m[k]['log_loss']:.4f}" for k in MODELS)
                       + f" | {i['percent']:+.2f}% {ci(i['interval'], '+.2f')} | "
                       f"{m['queue_imbalance']['macro_f1']:.3f} → {m['logistic']['macro_f1']:.3f} |")
    out += ["", "| Day | Stock | Trades | Before costs | After spread | After spread and fees (95% interval) |", "|---|---|---|---|---|---|"]
    for day, stocks in result["days"].items():
        for s, r in stocks.items():
            t = r["profit"]
            if t["trades"]:
                out.append(f"| {day} | {s} | {t['trades']:,} | "
                           + " | ".join(f"{t[k]['cents_per_share']:+.2f}¢" for k in ("before_costs", "after_spread", "after_fees"))
                           + f" {ci(t['after_fees']['interval'], '+.2f')} |")
            else:
                out.append(f"| {day} | {s} | 0 | | | |")
    return "\n".join(out)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--data", type=Path, default=Path("data"))
    ap.add_argument("--models", type=Path, default=Path("models"))
    ap.add_argument("--plot", type=Path, default=Path("docs/calibration.png"))
    args = ap.parse_args()
    result_path = args.models / "test.json"
    if result_path.exists():
        raise SystemExit(f"{result_path} exists. The test days are scored once; a changed model needs new test days.")
    commit = frozen_commit(args.models)
    frozen = json.loads((args.models / "logistic.json").read_text())
    chosen = json.loads((args.models / "validation.json").read_text())
    horizon = frozen["horizon"]

    net_path = args.models / "neural-net.json"
    nets = json.loads(net_path.read_text()) if net_path.exists() else {}

    # Load everything and check the C++ probabilities before touching a label.
    inputs, worst, compared = {}, 0.0, 0
    for day in ds.TEST_DAYS:
        for s in ds.SYMBOLS:
            rows = ds.load_rows(args.data, day, s)
            p = Logistic.from_json(frozen["models"][s]).predict(rows["x"])
            worst = max(worst, cpp_difference(args.data / day / f"{s}.pred", rows, p))
            compared += len(rows)
            inputs[day, s] = rows
    print(f"C++ vs Python: {compared:,} test rows, largest probability difference {worst:.2e}")
    if not worst <= 1e-5:
        raise SystemExit("C++ and Python probabilities differ by more than 0.00001; test days not scored")

    days: dict = {day: {} for day in ds.TEST_DAYS}
    for (day, s), rows in inputs.items():
        d = ds.label(rows, horizon)
        c = chosen["symbols"][s]
        p = {
            "frequencies": constant(np.array(c["class_frequencies"]), len(d.y)),
            "queue_imbalance": Logistic.from_json(frozen["baselines"][s]).predict(d.x),
            "logistic": Logistic.from_json(frozen["models"][s]).predict(d.x),
            "lightgbm": lgb.Booster(model_file=args.models / f"lightgbm-{s}.txt").predict(d.x),
        }
        if s in nets:
            p["neural_net"] = NeuralNet.from_json(nets[s]).predict(d.x)
        days[day][s] = {
            "rows": len(d.y),
            "class_shares": (np.bincount(d.y, minlength=3) / len(d.y)).tolist(),
            "models": {k: score(v, d) for k, v in p.items()},
            "queue_imbalance_vs_frequencies": ds.improvement(p["frequencies"], p["queue_imbalance"], d.y, d.block),
            "logistic_vs_queue_imbalance": ds.improvement(p["queue_imbalance"], p["logistic"], d.y, d.block),
            "lightgbm_vs_logistic": ds.improvement(p["logistic"], p["lightgbm"], d.y, d.block),
            **({"neural_net_vs_lightgbm": ds.improvement(p["lightgbm"], p["neural_net"], d.y, d.block)} if s in nets else {}),
            "profit": profit(d, p["logistic"], c["trading"]["threshold"], horizon),
            "calibration": calibration(p["logistic"], d.y),
        }
    winners = [
        s for s in ds.SYMBOLS if all(days[day][s]["logistic_vs_queue_imbalance"]["percent"] > 0 for day in ds.TEST_DAYS)]
    result = {
        "models_commit": commit, "horizon": horizon, "rows_compared_with_cpp": compared,
        "largest_cpp_difference": worst, "claim_holds": len(winners) >= CLAIM_STOCKS,
        "beats_queue_imbalance_on_both_days": winners, "days": days,
    }
    result_path.write_text(json.dumps(result, indent=1) + "\n")
    print(markdown(result))
    print(f"\nFull logistic beats queue imbalance on both days for {winners}: "
          f"claim {'holds' if result['claim_holds'] else 'FAILS'}")
    plot_calibration(days, args.plot)


if __name__ == "__main__":
    main()
