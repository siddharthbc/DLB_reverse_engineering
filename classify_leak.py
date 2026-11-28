"""Classify the victim's workload class from the observer's occupancy traces (leakage demo).

Usage: python classify_leak.py RESULT_DIR

For each condition (leaky / blind / padded) this builds a feature vector from every
occupancy trace, runs a leave-one-out nearest-centroid classifier, and reports the
accuracy and confusion matrix. Chance is 25% (four classes). Writes
RESULT_DIR/leak_summary.csv.

The point:
  leaky  - observer reads the victim's queue; should classify well above chance
  blind  - observer reads an unallocated queue; should be at chance (attribution)
  padded - victim pads occupancy to a constant; should be at chance (mitigation)
"""
import csv
import sys
from collections import defaultdict
from pathlib import Path

import numpy as np

NBINS = 10
CLASSES = ["light", "heavy", "bursty", "ramp"]


def trace_features(counts):
    c = np.asarray(counts, dtype=float)
    if c.size == 0:
        return None
    # Occupancy binned over the trace (shape), plus global magnitude and trend.
    idx = np.linspace(0, c.size, NBINS + 1).astype(int)
    binmeans = [c[idx[i]:idx[i + 1]].mean() if idx[i + 1] > idx[i] else 0.0 for i in range(NBINS)]
    x = np.arange(c.size, dtype=float)
    slope = np.polyfit(x, c, 1)[0] * c.size if c.size > 1 else 0.0  # rise across the trace
    return np.array(binmeans + [c.mean(), c.std(), c.max(), slope], dtype=float)


def load_condition(folder, cond):
    feats, labels = [], []
    for cls in range(len(CLASSES)):
        for f in sorted(folder.glob("leak-%s-c%d-t*.csv" % (cond, cls))):
            with open(f, newline="") as handle:
                rows = list(csv.DictReader(handle))
            counts = [int(r["count"]) for r in rows if int(r["errno"]) == 0]
            fv = trace_features(counts)
            if fv is not None:
                feats.append(fv)
                labels.append(cls)
    return np.array(feats), np.array(labels)


def loo_nearest_centroid(X, y):
    """Leave-one-out accuracy and confusion matrix with a nearest-centroid rule."""
    n, k = len(y), len(CLASSES)
    mu = X.mean(axis=0)
    sd = X.std(axis=0)
    sd[sd == 0] = 1.0
    Z = (X - mu) / sd
    conf = np.zeros((k, k), dtype=int)
    correct = 0
    for i in range(n):
        cents = {}
        for c in range(k):
            mask = (y == c) & (np.arange(n) != i)
            if mask.any():
                cents[c] = Z[mask].mean(axis=0)
        pred = min(cents, key=lambda c: np.linalg.norm(Z[i] - cents[c]))
        conf[y[i], pred] += 1
        correct += (pred == y[i])
    return correct / n, conf


def main():
    folder = Path(sys.argv[1])
    out = []
    for cond in ("leaky", "blind", "padded"):
        X, y = load_condition(folder, cond)
        if len(y) == 0:
            print("%s: no traces" % cond)
            continue
        acc, conf = loo_nearest_centroid(X, y)
        print("\n=== %s ===  n=%d  accuracy=%.1f%%  (chance=25.0%%)" % (cond, len(y), 100 * acc))
        print("   confusion (rows=true, cols=predicted): " + "  ".join("%-6s" % c for c in CLASSES))
        for r in range(len(CLASSES)):
            print("   %-8s " % CLASSES[r] + "  ".join("%-6d" % conf[r, c] for c in range(len(CLASSES))))
        out.append({"condition": cond, "n": len(y), "accuracy_pct": round(100 * acc, 1),
                    "chance_pct": round(100.0 / len(CLASSES), 1)})

    with open(folder / "leak_summary.csv", "w", newline="") as handle:
        w = csv.DictWriter(handle, fieldnames=["condition", "n", "accuracy_pct", "chance_pct"])
        w.writeheader()
        w.writerows(out)
    print("\nwrote", folder / "leak_summary.csv")


if __name__ == "__main__":
    main()
