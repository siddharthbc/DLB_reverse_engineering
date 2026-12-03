"""Summarize a reorder_bench result folder (experiment 3 "gaps" or 4 "window").

Usage: python summarize_reorder.py RESULT_DIR

Reads events.csv (and trials.csv for the window experiment), checks every trial,
prints one row per condition, and writes summary.csv into RESULT_DIR.
"""
import csv
import statistics
import sys
from collections import Counter, defaultdict
from pathlib import Path


def load(path):
    with open(path, newline="") as handle:
        return list(csv.DictReader(handle))


def quantile(values, p):
    ordered = sorted(values)
    if len(ordered) == 1:
        return ordered[0]
    k = (len(ordered) - 1) * p
    lo = int(k)
    hi = min(lo + 1, len(ordered) - 1)
    return ordered[lo] + (ordered[hi] - ordered[lo]) * (k - lo)


def us(values):
    """Median and middle 50% of nanosecond values, in microseconds."""
    if not values:
        return ""
    return "%.2f (%.2f-%.2f)" % (statistics.median(values) / 1000,
                                 quantile(values, 0.25) / 1000,
                                 quantile(values, 0.75) / 1000)


def spread(values):
    """A single value when every trial agrees, otherwise the range."""
    values = [int(v) for v in values]
    return str(values[0]) if len(set(values)) == 1 else "%d-%d" % (min(values), max(values))


def ids(events):
    return " ".join(str(e) for e in sorted(events)) or "-"


def summarize_gaps(folder):
    rows = load(folder / "events.csv")
    trials = defaultdict(list)
    for row in rows:
        trials[(row["block"], row["position"], row["trial"])].append(row)
    conditions = defaultdict(list)
    for key, events in trials.items():
        assert len(events) == 8 and sorted(int(e["event_id"]) for e in events) == list(range(8)), key
        assert sorted(int(e["output_rank"]) for e in events) == list(range(8)), key
        first = events[0]
        conditions[(first["mode"], int(first["first_gap"]), int(first["window_us"]))].append(events)
    out = []
    for (mode, first_gap, window_us), group in sorted(conditions.items(),
                                                      key=lambda kv: (kv[0][1], kv[0][0])):
        patterns, orders = Counter(), Counter()
        lat_first, lat_last, lat_second_first, lat_second_last = [], [], [], []
        windows, retries, restored = [], 0, 0
        for events in group:
            by_phase = {p: sorted(int(e["event_id"]) for e in events
                                  if int(e["phase_at_receive"]) == p) for p in (1, 2, 3)}
            patterns[tuple(ids(by_phase[p]) for p in (1, 2, 3))] += 1
            ranked = sorted(events, key=lambda e: int(e["output_rank"]))
            orders[" ".join(e["event_id"] for e in ranked)] += 1
            restored += int(events[0]["matches_input_order"])
            retries += sum(int(e["send_retries"]) + int(e["forward_retries"]) for e in events)
            windows += [int(events[0]["window1_ns"]), int(events[0]["window2_ns"])]
            gap1 = int(events[0]["first_gap_forward_end_ns"])
            gap2 = int(events[0]["second_gap_forward_end_ns"])
            # A result must never precede the forward of its own event.
            assert all(int(e["output_recv_ns"]) > int(e["forward_end_ns"]) for e in events)
            phase2 = [int(e["output_recv_ns"]) - gap1 for e in events if e["phase_at_receive"] == "2"]
            phase3 = [int(e["output_recv_ns"]) - gap2 for e in events if e["phase_at_receive"] == "3"]
            if phase2:
                lat_first.append(min(phase2)); lat_last.append(max(phase2))
            if phase3:
                lat_second_first.append(min(phase3)); lat_second_last.append(max(phase3))
        (pattern, count), = patterns.most_common(1)
        (order, order_count), = orders.most_common(1)
        out.append({
            "mode": mode, "first_gap_forwarded": first_gap, "window_us": window_us,
            "trials": len(group),
            "results_while_both_gaps_open": pattern[0],
            "results_after_first_gap_closed": pattern[1],
            "results_after_second_gap_closed": pattern[2],
            "trials_with_this_pattern": count,
            "delivery_order": order, "trials_with_this_order": order_count,
            "trials_in_submission_order": restored,
            "queue_inflight_after_window1": spread(g[0]["inflight_after_window1"] for g in group),
            "queue_inflight_after_window2": spread(g[0]["inflight_after_window2"] for g in group),
            "queue_inflight_at_end": spread(g[0]["inflight_at_end"] for g in group),
            "first_result_after_first_gap_us": us(lat_first),
            "last_result_after_first_gap_us": us(lat_last),
            "first_result_after_second_gap_us": us(lat_second_first),
            "last_result_after_second_gap_us": us(lat_second_last),
            "measured_window_us": us(windows), "retries": retries,
        })
    return out, len(trials), len(rows)


def summarize_window(folder):
    trials = load(folder / "trials.csv")
    events = load(folder / "events.csv")
    per_trial = defaultdict(list)
    for row in events:
        per_trial[(row["block"], row["position"], row["trial"])].append(row)
    assert len(per_trial) == len(trials)
    for key, rows in per_trial.items():
        total = int(rows[0]["total"])
        assert len(rows) == total and sorted(int(r["event_id"]) for r in rows) == list(range(total)), key
        assert sorted(int(r["output_rank"]) for r in rows) == list(range(total)), key
        assert all(int(r["output_recv_ns"]) > int(r["forward_end_ns"]) > int(r["worker_recv_ns"])
                   > int(r["send_end_ns"]) for r in rows), key
    conditions = defaultdict(list)
    for row in trials:
        conditions[(row["mode"], row["event0"], int(row["stall_us"]), int(row["credits"]),
                    int(row["cq_depth"]), int(row["seq_numbers"]), int(row["total"]))].append(row)
    out = []
    for key, group in sorted(conditions.items(),
                             key=lambda kv: (kv[0][2], kv[0][3], kv[0][4], kv[0][5],
                                             kv[0][0], kv[0][1] != "hold", kv[0][6])):
        mode, event0, stall_us, credits, cq_depth, seq_numbers, total = key
        held = event0 == "hold"
        out.append({
            "mode": mode, "event0": event0, "stall_us": stall_us, "credits": credits,
            "cq_depth": cq_depth, "seq_numbers": seq_numbers, "offered": total,
            "trials": len(group),
            "producer_accepted": spread(r["snap_sent"] for r in group),
            "delivered_to_workers": spread(r["snap_worker_recv"] for r in group),
            "forwards_accepted": spread(r["snap_forwarded"] for r in group),
            "received_by_consumer": spread(r["snap_sink"] for r in group),
            "pending_behind_event0": spread(r["snap_pending"] for r in group),
            "queue_inflight": spread(r["in_queue_inflight"] for r in group),
            "queue_waiting": spread(r["in_queue_waiting"] for r in group),
            "hold_port_inflight": spread(r["hold_port_inflight"] for r in group),
            "forward_port_inflight": spread(r["forward_port_inflight"] for r in group),
            "output_queue_inflight": spread(r["out_queue_inflight"] for r in group),
            "output_queue_waiting": spread(r["out_queue_waiting"] for r in group),
            "send_retries": sum(int(r["send_retries"]) for r in group),
            "forward_retries": sum(int(r["forward_retries"]) for r in group),
            "progress_stopped_at_us": us([int(r["plateau_ns"]) for r in group]),
            "first_result_after_release_us": us(
                [int(r["first_output_after_release_ns"]) - int(r["release_end_ns"])
                 for r in group]) if held else "",
            "drained_after_release_us": us(
                [int(r["done_ns"]) - int(r["release_end_ns"]) for r in group]) if held else "",
            "trials_fully_drained": len(group),
            "trials_in_submission_order": sum(int(r["matches_input_order"]) for r in group),
            "queue_inflight_at_end": spread(r["end_in_queue_inflight"] for r in group),
            "queue_waiting_at_end": spread(r["end_in_queue_waiting"] for r in group),
        })
    return out, len(trials), len(events)


def main():
    folder = Path(sys.argv[1])
    window = (folder / "trials.csv").exists()
    summary, trials, records = summarize_window(folder) if window else summarize_gaps(folder)
    with open(folder / "summary.csv", "w", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(summary[0]))
        writer.writeheader()
        writer.writerows(summary)
    print("Validated %d trials and %d event records in %s" % (trials, records, folder.name))
    for row in summary:
        print(" | ".join("%s=%s" % item for item in row.items()))


if __name__ == "__main__":
    main()
