"""Correlate an observer's cross-domain reads with the driver's ground truth (5a).

Usage: python correlate_share.py RESULT_DIR [--guard-ms N]

Reads RESULT_DIR/truth.csv (the driver's programmed occupancy over time) and
RESULT_DIR/poll.csv (the observer's timestamped reads of the driver's queue), both
on the same CLOCK_MONOTONIC_RAW timebase. Labels each observer sample with the true
occupancy at that instant, excludes a short guard window around each transition, and
reports per-plateau and overall how faithfully the observer recovered the truth.
Writes RESULT_DIR/correlation.csv. Also summarizes the ID sweep in sweep.csv.
"""
import csv
import statistics
import sys
from collections import Counter
from pathlib import Path


def load(path):
    with open(path, newline="") as handle:
        return list(csv.DictReader(handle))


def main():
    folder = Path(sys.argv[1])
    guard_ns = 5_000_000
    if "--guard-ms" in sys.argv:
        guard_ns = int(sys.argv[sys.argv.index("--guard-ms") + 1]) * 1_000_000

    truth = load(folder / "truth.csv")
    poll = load(folder / "poll.csv")
    events = [(int(r["abs_ns"]), r["phase"], int(r["level"])) for r in truth]
    events.sort()

    # Step function: the true occupancy becomes `level` at a plateau event and 0 at
    # a drain event, effective from that timestamp until the next event.
    segments = []  # (start_ns, end_ns, level, phase)
    for i, (t, phase, level) in enumerate(events):
        end = events[i + 1][0] if i + 1 < len(events) else t + 10**12
        segments.append((t, end, level, phase))

    def true_level(ts):
        for start, end, level, phase in segments:
            if start <= ts < end:
                return level, phase, start, end
        return None

    rows = []
    matched = total = 0
    per_plateau = {}  # start_ns -> dict
    for r in poll:
        ts = int(r["abs_ns"])
        cnt = int(r["count"])
        err = int(r["errno"])
        seg = true_level(ts)
        if seg is None:
            continue
        level, phase, start, end = seg
        in_guard = ts < start + guard_ns or ts >= end - guard_ns
        rows.append((ts, cnt, level, phase, int(in_guard), err))
        if phase == "plateau" and not in_guard and err == 0:
            total += 1
            matched += (cnt == level)
            p = per_plateau.setdefault(start, {"level": level, "obs": []})
            p["obs"].append(cnt)

    with open(folder / "correlation.csv", "w", newline="") as handle:
        w = csv.writer(handle)
        w.writerow(["abs_ns", "observed_count", "true_level", "phase", "in_guard", "errno"])
        w.writerows(rows)

    print("Plateau recovery (observer reads of a queue it does not own):")
    print("  %-8s %-10s %-10s %-8s %-7s" % ("true", "obs_median", "obs_mode", "samples", "match%"))
    plateau_hits = plateau_total = 0
    for start in sorted(per_plateau):
        p = per_plateau[start]
        obs = p["obs"]
        if not obs:
            continue
        mode = Counter(obs).most_common(1)[0][0]
        hits = sum(1 for v in obs if v == p["level"])
        plateau_hits += hits
        plateau_total += len(obs)
        print("  %-8d %-10.1f %-10d %-8d %-7.1f" %
              (p["level"], statistics.median(obs), mode, len(obs), 100.0 * hits / len(obs)))
    print("\nOverall: %d of %d non-transition plateau samples matched the true "
          "occupancy exactly (%.2f%%)." %
          (plateau_hits, plateau_total, 100.0 * plateau_hits / max(1, plateau_total)))

    # Sweep: how many queues the observer could read, and which were foreign.
    sweep_path = folder / "sweep.csv"
    if sweep_path.exists():
        sweep = load(sweep_path)
        q = [r for r in sweep if r["scope"] == "queue"]
        readable = [r for r in q if int(r["errno"]) == 0]
        foreign_live = [r for r in q if int(r["errno"]) == 0 and int(r["is_own"]) == 0
                        and int(r["limit"]) > 0]
        print("\nID sweep: %d of %d queue IDs returned a value without error; "
              "%d foreign queues showed a nonzero limit (an allocated queue in another "
              "domain)." % (len(readable), len(q), len(foreign_live)))
        for r in foreign_live:
            print("  foreign queue id=%s limit=%s count=%s waiting=%s" %
                  (r["id"], r["limit"], r["count"], r["waiting"]))


if __name__ == "__main__":
    main()
