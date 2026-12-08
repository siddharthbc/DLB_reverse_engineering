"""Plot the load-balancer comparison: p99 dispatch latency vs offered load.

Usage: python plot_lb.py RESULT_DIR
Reads RESULT_DIR/lb_summary.csv and writes RESULT_DIR/latency-vs-load.png
(two panels: balanced workers, and one worker 4x slower), log-scale latency.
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
COLOR = {"dlb": "#2a78d6", "mutex": "#c8781e", "rr": "#b03a2e"}
LABEL = {"dlb": "DLB (hardware)", "mutex": "Shared locked queue", "rr": "Static round-robin"}
MODES = ["dlb", "mutex", "rr"]


def load(path):
    with open(path, newline="") as handle:
        return list(csv.DictReader(handle))


folder = Path(sys.argv[1])
rows = load(folder / "lb_summary.csv")

plt.rcParams.update({"font.family": ["Segoe UI", "DejaVu Sans"], "font.size": 10.5})
fig, axes = plt.subplots(1, 2, figsize=(11, 4.8), dpi=170, sharey=True)
fig.patch.set_facecolor(SURFACE)
panels = [(2, "Balanced workers"), (3, "One worker 4× slower")]

for ax, (block, title) in zip(axes, panels):
    ax.set_facecolor(SURFACE)
    for m in MODES:
        pts = sorted((int(r["rate_keps"]), float(r["p99_us"])) for r in rows
                     if int(r["block"]) == block and r["mode"] == m)
        if pts:
            ax.plot([p[0] / 1000 for p in pts], [p[1] for p in pts], color=COLOR[m],
                    linewidth=1.9, marker="o", markersize=6, markeredgecolor=SURFACE,
                    markeredgewidth=1.2, solid_capstyle="round", zorder=3)
    ax.set_yscale("log")
    ax.set_xlim(0.3, 1.9)
    ax.set_ylim(0.5, 600000)
    ax.set_xticks([0.4, 0.8, 1.2, 1.6])
    ax.grid(axis="y", color=GRID, linewidth=0.8, which="major")
    ax.set_axisbelow(True)
    ax.tick_params(colors=MUTED, length=0, labelsize=10)
    for side in ("top", "right", "left"):
        ax.spines[side].set_visible(False)
    ax.spines["bottom"].set_color(BASELINE)
    ax.set_title(title, loc="left", color=SECONDARY, fontsize=11.5, pad=10)
    ax.set_xlabel("Offered load (million events/s)", color=SECONDARY, labelpad=8)

axes[0].set_yticks([1, 10, 100, 1000, 10000, 100000])
axes[0].set_yticklabels(["1 µs", "10 µs", "100 µs", "1 ms", "10 ms", "100 ms"])
axes[0].set_ylabel("p99 dispatch latency", color=SECONDARY, labelpad=8)

fig.suptitle("DLB holds tail latency near 1 µs where software balancers blow up",
             x=0.045, y=0.975, ha="left", color=INK, fontsize=14, fontweight="bold")
fig.legend(handles=[Line2D([], [], color=COLOR[m], linewidth=2.2, marker="o",
                           markersize=6, markeredgecolor=SURFACE, label=LABEL[m]) for m in MODES],
           loc="upper left", bbox_to_anchor=(0.045, 0.93), ncol=3, frameon=False,
           labelcolor=SECONDARY, fontsize=9.8, handlelength=1.8, columnspacing=1.6)
fig.text(0.045, 0.02, "Artemisia, Intel DLB 2.0 · 8 workers, 4 µs/item · p99 of 5 trials · raw "
         "throughput is similar for all three (1.8–1.9 M events/s); the difference is tail latency",
         color=MUTED, fontsize=9.3, ha="left")
fig.subplots_adjust(left=0.085, right=0.985, top=0.80, bottom=0.17, wspace=0.08)
fig.savefig(folder / "latency-vs-load.png", facecolor=SURFACE)
print("wrote", folder / "latency-vs-load.png")
