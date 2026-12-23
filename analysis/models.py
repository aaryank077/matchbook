"""The model ladder. Everything is fitted on training days only."""
from __future__ import annotations

from dataclasses import dataclass

import lightgbm as lgb
import numpy as np
from sklearn.linear_model import LogisticRegression
from sklearn.neural_network import MLPClassifier

from dataset import FEATURES, log_loss


@dataclass
class Logistic:
    """Multinomial logistic regression on standardized columns."""

    columns: list[int]
    mean: np.ndarray
    scale: np.ndarray
    weights: np.ndarray  # (3, columns): down, flat, up
    intercept: np.ndarray

    @classmethod
    def fit(cls, x: np.ndarray, y: np.ndarray, columns: list[int], penalty: float) -> "Logistic":
        """`penalty` is the L2 strength relative to the mean log loss, so it doesn't depend on the row count."""
        x = x[:, columns]
        mean, scale = x.mean(axis=0), x.std(axis=0)
        assert (scale > 0).all(), "constant feature"
        m = LogisticRegression(alpha=penalty * len(y), max_iter=1000, tol=1e-5).fit((x - mean) / scale, y)
        assert list(m.classes_) == [0, 1, 2], m.classes_
        assert m.n_iter_.max() < 1000, "did not converge"
        return cls(columns, mean, scale, m.coef_, m.intercept_)

    def predict(self, x: np.ndarray) -> np.ndarray:
        z = (x[:, self.columns] - self.mean) / self.scale @ self.weights.T + self.intercept
        e = np.exp(z - z.max(axis=1, keepdims=True))
        return e / e.sum(axis=1, keepdims=True)

    def to_json(self) -> dict:
        return {
            "features": [FEATURES[c] for c in self.columns],
            "mean": self.mean.tolist(),
            "scale": self.scale.tolist(),
            "weights": self.weights.tolist(),
            "intercept": self.intercept.tolist(),
        }

    @classmethod
    def from_json(cls, d: dict) -> "Logistic":
        arrays = [np.array(d[k]) for k in ("mean", "scale", "weights", "intercept")]
        return cls([FEATURES.index(f) for f in d["features"]], *arrays)


TREE_PARAMS = {
    "objective": "multiclass", "num_class": 3, "metric": "multi_logloss", "learning_rate": 0.05, "num_leaves": 15,
    "min_data_in_leaf": 1000, "lambda_l2": 10.0, "feature_fraction": 0.8, "bagging_fraction": 0.5, "bagging_freq": 1,
    "seed": 1, "deterministic": True, "force_row_wise": True, "verbose": -1,
}  # fmt: skip


def fit_trees(x, y, x_val, y_val, threads: int) -> lgb.Booster:
    train = lgb.Dataset(x, y, feature_name=FEATURES)
    return lgb.train(
        TREE_PARAMS | {"num_threads": threads}, train, num_boost_round=1000,
        valid_sets=[lgb.Dataset(x_val, y_val, reference=train)],
        callbacks=[lgb.early_stopping(30, verbose=False)],
    )


@dataclass
class NeuralNet:
    """Two small hidden layers on standardized features, clipped to +-10 deviations."""

    mean: np.ndarray
    scale: np.ndarray
    weights: list[np.ndarray]
    biases: list[np.ndarray]

    @classmethod
    def fit(cls, x, y, x_val, y_val, max_epochs: int = 40, patience: int = 4) -> tuple["NeuralNet", int]:
        """Early stopping on the validation day, like the trees. Returns the net and its epoch."""
        mean, scale = x.mean(axis=0), x.std(axis=0)
        z = np.clip((x - mean) / scale, -10, 10)
        m = MLPClassifier((32, 16), alpha=1e-4, batch_size=1024, learning_rate_init=1e-3, random_state=1)
        best, best_loss, best_epoch = None, np.inf, 0
        for epoch in range(1, max_epochs + 1):
            m.partial_fit(z, y, classes=[0, 1, 2])
            net = cls(mean, scale, [w.copy() for w in m.coefs_], [b.copy() for b in m.intercepts_])
            loss = log_loss(net.predict(x_val), y_val)
            if loss < best_loss:
                best, best_loss, best_epoch = net, loss, epoch
            elif epoch - best_epoch >= patience:
                break
        return best, best_epoch

    def predict(self, x: np.ndarray) -> np.ndarray:
        z = np.clip((x - self.mean) / self.scale, -10, 10)
        for w, b in zip(self.weights[:-1], self.biases[:-1]):
            z = np.maximum(z @ w + b, 0)
        z = z @ self.weights[-1] + self.biases[-1]
        e = np.exp(z - z.max(axis=1, keepdims=True))
        return e / e.sum(axis=1, keepdims=True)

    def to_json(self) -> dict:
        return {"mean": self.mean.tolist(), "scale": self.scale.tolist(),
                "weights": [w.tolist() for w in self.weights], "biases": [b.tolist() for b in self.biases]}

    @classmethod
    def from_json(cls, d: dict) -> "NeuralNet":
        return cls(np.array(d["mean"]), np.array(d["scale"]),
                   [np.array(w) for w in d["weights"]], [np.array(b) for b in d["biases"]])


def constant(frequencies: np.ndarray, n: int) -> np.ndarray:
    return np.broadcast_to(frequencies, (n, 3))
