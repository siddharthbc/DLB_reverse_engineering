"""Classify the victim's workload profile from the observer's occupancy traces (experiment 10).

Usage: python3 classify_exp10.py RESULT_DIR

For each condition (leaky / blind / padded) this builds a feature vector from
every occupancy trace, runs a leave-one-out nearest-centroid classifier, and
reports the accuracy and confusion matrix.  Chance is 25% (four profiles).

Compares results against the experiment 5a baseline:
  5a leaky  100.0%   (synthetic park-and-hold victim)
  5a blind   25.0%
  5a padded  26.2%

Writes RESULT_DIR/exp10_classify.csv.
"""
import csv
import sys
from pathlib import Path

import numpy as np

NBINS = 10
PROFILES = ["web", "batch", "stream", "ramp"]
BASELINE_5A = {"leaky": 100.0, "blind": 25.0, "padded": 26.2}


def trace_features(counts):
    c = np.asarray(counts, dtype=float)
    if c.size == 0:
        return None
    idx = np.linspace(0, c.size, NBINS + 1).astype(int)
    binmeans = [
        c[idx[i] : idx[i + 1]].mean() if idx[i + 1] > idx[i] else 0.0
        for i in range(NBINS)
    ]
    x = np.arange(c.size, dtype=float)
    slope = np.polyfit(x, c, 1)[0] * c.size if c.size > 1 else 0.0
    return np.array(
        binmeans + [c.mean(), c.std(), c.max(), slope], dtype=float
    )


def load_condition(folder, cond):
    feats, labels = [], []
    for p in range(len(PROFILES)):
        for f in sorted(folder.glob("exp10-%s-p%d-t*.csv" % (cond, p))):
            with open(f, newline="") as h:
                rows = list(csv.DictReader(h))
            counts = [int(r["count"]) for r in rows if int(r["errno"]) == 0]
            fv = trace_features(counts)
            if fv is not None:
                feats.append(fv)
                labels.append(p)
    if not feats:
        return np.empty((0, NBINS + 4)), np.empty(0, dtype=int)
    return np.array(feats), np.array(labels)


def loo_nearest_centroid(X, y):
    """Leave-one-out accuracy and confusion matrix with nearest-centroid."""
    n, k = len(y), len(PROFILES)
    mu, sd = X.mean(axis=0), X.std(axis=0)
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
        if not cents:
            continue
        pred = min(cents, key=lambda c: np.linalg.norm(Z[i] - cents[c]))
        conf[y[i], pred] += 1
        correct += pred == y[i]
    return correct / max(n, 1), conf


def main():
    folder = Path(sys.argv[1])
    out_rows = []
    for cond in ("leaky", "blind", "padded"):
        X, y = load_condition(folder, cond)
        if len(y) == 0:
            print("%s: no traces" % cond)
            continue
        acc, conf = loo_nearest_centroid(X, y)
        bl = BASELINE_5A.get(cond, 25.0)
        print(
            "\n=== %s ===  n=%d  accuracy=%.1f%%  "
            "(5a baseline=%.1f%%  chance=25.0%%)" % (cond, len(y), 100 * acc, bl)
        )
        hdr = "  ".join("%-7s" % p for p in PROFILES)
        print("   confusion (rows=true, cols=predicted):  " + hdr)
        for r in range(len(PROFILES)):
            vals = "  ".join(
                "%-7d" % conf[r, c] for c in range(len(PROFILES))
            )
            print("   %-8s " % PROFILES[r] + vals)
        delta = 100 * acc - bl
        print("   delta from 5a: %+.1f pp" % delta)
        out_rows.append(
            {
                "condition": cond,
                "n": len(y),
                "accuracy_pct": round(100 * acc, 1),
                "baseline_5a_pct": bl,
                "chance_pct": 25.0,
                "delta_pp": round(delta, 1),
            }
        )

    csv_path = folder / "exp10_classify.csv"
    with open(csv_path, "w", newline="") as h:
        w = csv.DictWriter(
            h,
            fieldnames=[
                "condition",
                "n",
                "accuracy_pct",
                "baseline_5a_pct",
                "chance_pct",
                "delta_pp",
            ],
        )
        w.writeheader()
        w.writerows(out_rows)
    print("\nwrote", csv_path)


if __name__ == "__main__":
    main()
