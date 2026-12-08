"""Compare victim latency across the 5b conditions.

Usage: python compare_5b.py RESULT_DIR

Pools the per-rep latency samples for each condition (baseline / dlb / cpu), reports
percentiles, and states whether the attacker's DLB load shifted the victim's latency
more than the matched CPU-only load. Writes RESULT_DIR/latency_summary.csv.
"""
import csv
import statistics
import sys
from pathlib import Path


def load(folder, cond):
    vals = []
    for f in sorted(folder.glob("lat-%s-rep*.csv" % cond)):
        with open(f, newline="") as handle:
            next(handle, None)
            vals += [int(x) for x in handle if x.strip()]
    return sorted(vals)


def pct(s, p):
    if not s:
        return 0
    return s[int(p * (len(s) - 1) + 0.5)]


def main():
    folder = Path(sys.argv[1])
    conds = ["baseline", "dlb", "cpu"]
    data = {c: load(folder, c) for c in conds}

    rows = []
    print("%-9s %9s %8s %8s %8s %8s %9s" % ("cond", "n", "mean", "p50", "p90", "p99", "max"))
    for c in conds:
        s = data[c]
        if not s:
            print("%-9s  (no data)" % c)
            continue
        row = {"condition": c, "n": len(s), "mean_ns": round(statistics.fmean(s)),
               "p50_ns": pct(s, 0.5), "p90_ns": pct(s, 0.9), "p99_ns": pct(s, 0.99),
               "p999_ns": pct(s, 0.999), "max_ns": s[-1]}
        rows.append(row)
        print("%-9s %9d %8.0f %8d %8d %8d %9d" %
              (c, row["n"], row["mean_ns"], row["p50_ns"], row["p90_ns"], row["p99_ns"], row["max_ns"]))

    with open(folder / "latency_summary.csv", "w", newline="") as handle:
        w = csv.DictWriter(handle, fieldnames=["condition", "n", "mean_ns", "p50_ns",
                                               "p90_ns", "p99_ns", "p999_ns", "max_ns"])
        w.writeheader()
        w.writerows(rows)

    if all(data[c] for c in conds):
        b50, b90, b99 = pct(data["baseline"], 0.5), pct(data["baseline"], 0.9), pct(data["baseline"], 0.99)
        def shift(c, b, p):
            return pct(data[c], p) - b
        print("\nShift vs baseline (ns):")
        print("  DLB load:      p50 %+d   p90 %+d   p99 %+d" %
              (shift("dlb", b50, 0.5), shift("dlb", b90, 0.9), shift("dlb", b99, 0.99)))
        print("  CPU-only load: p50 %+d   p90 %+d   p99 %+d" %
              (shift("cpu", b50, 0.5), shift("cpu", b90, 0.9), shift("cpu", b99, 0.99)))
        dlb_p50 = shift("dlb", b50, 0.5)
        cpu_p50 = shift("cpu", b50, 0.5)
        print("\nRule: a DLB-specific timing channel requires the DLB-load shift to exceed "
              "the CPU-only shift by a clear margin.")
        print("  DLB p50 shift = %+d ns, CPU-only p50 shift = %+d ns" % (dlb_p50, cpu_p50))


if __name__ == "__main__":
    main()
