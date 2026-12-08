"""Summarize the load-balancer comparison (lb_bench).

Usage: python analyze_lb.py RESULT_DIR
Reads RESULT_DIR/lb.csv, takes the median across trials of throughput and latency per
condition, writes RESULT_DIR/lb_summary.csv, and prints the throughput and the p99
dispatch-latency tables (balanced and imbalanced).
"""
import csv
import statistics
import sys
from collections import defaultdict
from pathlib import Path

MODES = ["dlb", "mutex", "rr"]


def main():
    folder = Path(sys.argv[1])
    rows = list(csv.DictReader(open(folder / "lb.csv", newline="")))
    g = defaultdict(lambda: defaultdict(list))
    for r in rows:
        key = (int(r["block"]), r["mode"], int(r["rate_keps"]), int(r["slow_mult"]))
        g[key]["eps"].append(float(r["achieved_eps"]))
        g[key]["p50"].append(int(r["p50_ns"]))
        g[key]["p99"].append(int(r["p99_ns"]))

    out = []
    for key in sorted(g):
        block, mode, rate, slow = key
        d = g[key]
        out.append({"block": block, "mode": mode, "rate_keps": rate, "slow_mult": slow,
                    "trials": len(d["eps"]),
                    "achieved_Meps": round(statistics.median(d["eps"]) / 1e6, 3),
                    "p50_us": round(statistics.median(d["p50"]) / 1e3, 2),
                    "p99_us": round(statistics.median(d["p99"]) / 1e3, 2)})
    with open(folder / "lb_summary.csv", "w", newline="") as h:
        w = csv.DictWriter(h, fieldnames=list(out[0]))
        w.writeheader()
        w.writerows(out)

    print("Phase A - throughput, open loop (higher is better):")
    for m in MODES:
        v = [r["achieved_Meps"] for r in out if r["block"] == 1 and r["mode"] == m]
        if v:
            print("  %-6s %.3f Meps" % (m, v[0]))

    for ph, name in ((2, "balanced workers"), (3, "one worker 4x slower")):
        print("\nPhase %d - p99 dispatch latency in us, %s (lower is better):" % (ph, name))
        print("  %-10s" % "rate keps" + "".join("%9s" % m for m in MODES))
        rates = sorted({r["rate_keps"] for r in out if r["block"] == ph})
        for rate in rates:
            cells = []
            for m in MODES:
                v = [r["p99_us"] for r in out if r["block"] == ph and r["mode"] == m and r["rate_keps"] == rate]
                cells.append("%9s" % (("%.1f" % v[0]) if v else "-"))
            print("  %-10d" % rate + "".join(cells))
    print("\nwrote", folder / "lb_summary.csv")


if __name__ == "__main__":
    main()
