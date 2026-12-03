"""Plot experiment 4 stage counts against the number of events offered.

Usage: python plot_reorder_window.py RESULT_DIR
Reads RESULT_DIR/summary.csv (written by summarize_reorder.py) and writes
RESULT_DIR/stage-counts-vs-offered.png.
"""
import csv
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

SURFACE, INK, SECONDARY, MUTED = "#fcfcfb", "#0b0b0b", "#52514e", "#898781"
GRID, BASELINE = "#e1e0d9", "#c3c2b7"
ACCENT, CONTEXT = "#2a78d6", "#898781"   # the series under test; both controls
TICKS = [0, 16, 32, 48, 64, 80, 96]

folder = Path(sys.argv[1])
with open(folder / "summary.csv", newline="") as handle:
    rows = list(csv.DictReader(handle))

series = {}
for row in rows:
    key = (row["mode"], row["event0"])
    # The caption says every trial agreed, so a range such as "63-64" must fail here.
    series.setdefault(key, []).append((int(row["offered"]), int(row["delivered_to_workers"]),
                                       int(row["received_by_consumer"]), int(row["trials"])))
for values in series.values():
    values.sort()
held = series[("ordered", "hold")]
controls = [series[("unordered", "hold")], series[("ordered", "immediate")]]
trials = {v[3] for values in series.values() for v in values}
assert len(trials) == 1, trials

plt.rcParams.update({"font.family": ["Segoe UI", "DejaVu Sans"], "font.size": 10.5})
fig, axes = plt.subplots(1, 2, figsize=(10, 5.0), dpi=170, sharey=True)
fig.patch.set_facecolor(SURFACE)
panels = [("Delivered to workers", 1), ("Received by the consumer", 2)]
for ax, (title, column) in zip(axes, panels):
    ax.set_facecolor(SURFACE)
    for values in controls:
        ax.plot([v[0] for v in values], [v[column] for v in values], color=CONTEXT,
                linewidth=1.6, marker="o", markersize=6.5, markeredgecolor=SURFACE,
                markeredgewidth=1.4, solid_capstyle="round", zorder=2)
    ax.plot([v[0] for v in held], [v[column] for v in held], color=ACCENT, linewidth=1.6,
            marker="o", markersize=6.5, markeredgecolor=SURFACE, markeredgewidth=1.4,
            solid_capstyle="round", zorder=3)
    ax.set_title(title, loc="left", color=SECONDARY, fontsize=11.5, pad=10)
    ax.set_xlim(27, 101)
    ax.set_ylim(-5, 104)
    ax.set_xticks(TICKS[2:])
    ax.set_yticks(TICKS)
    ax.grid(axis="y", color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)
    ax.tick_params(colors=MUTED, length=0, labelsize=10)
    for side in ("top", "right", "left"):
        ax.spines[side].set_visible(False)
    ax.spines["bottom"].set_color(BASELINE)
    ax.set_xlabel("Events offered per trial, including event 0", color=SECONDARY, labelpad=8)
axes[0].set_ylabel("Events when progress stopped", color=SECONDARY, labelpad=8)

last = held[-1]
axes[0].annotate("Stops at 64 delivered:\nevent 0 plus 63 later events", (last[0], last[1]),
                 xytext=(0, -9), textcoords="offset points", ha="right", va="top",
                 color=INK, fontsize=10, linespacing=1.35)
axes[0].annotate("Every offered event delivered", (controls[1][-1][0], controls[1][-1][1]),
                 xytext=(-12, 2), textcoords="offset points", ha="right", va="center",
                 color=INK, fontsize=10)
axes[1].annotate("No results while event 0 is held", (last[0], last[2]),
                 xytext=(0, 9), textcoords="offset points", ha="right", va="bottom",
                 color=INK, fontsize=10)
axes[1].annotate("Results arrive as they are forwarded", (controls[1][-1][0], controls[1][-1][2]),
                 xytext=(-12, 2), textcoords="offset points", ha="right", va="center",
                 color=INK, fontsize=10)

fig.suptitle("Holding event 0 stops an ordered queue at 64 delivered events",
             x=0.065, y=0.975, ha="left", color=INK, fontsize=14.5, fontweight="bold")
key = dict(linewidth=1.6, marker="o", markersize=6.5, markeredgecolor=SURFACE, markeredgewidth=1.4)
fig.legend(handles=[Line2D([], [], color=ACCENT, label="Ordered queue, event 0 held", **key),
                    Line2D([], [], color=CONTEXT, label="Controls: unordered queue with event 0 held, "
                           "and ordered queue with event 0 forwarded at once", **key)],
           loc="upper left", bbox_to_anchor=(0.058, 0.925), ncol=2, frameon=False,
           labelcolor=SECONDARY, fontsize=10, handlelength=2.2, columnspacing=2.0)
fig.text(0.065, 0.022, "Artemisia, Intel DLB 2.0 · ordered queue configured with 64 sequence numbers · "
         "%d trials per point, identical counts in every trial" % trials.pop(),
         color=MUTED, fontsize=9.5, ha="left")
fig.subplots_adjust(left=0.065, right=0.985, top=0.80, bottom=0.165, wspace=0.07)
fig.savefig(folder / "stage-counts-vs-offered.png", facecolor=SURFACE)
print("wrote", folder / "stage-counts-vs-offered.png")
