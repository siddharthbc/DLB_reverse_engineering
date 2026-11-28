"""Plot experiment 5a: an observer in a separate domain recovers the driver's queue
occupancy over time.

Usage: python plot_share_5a.py RESULT_DIR
Reads RESULT_DIR/truth.csv and RESULT_DIR/poll.csv and writes
RESULT_DIR/occupancy-recovered.png.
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
ACCENT, CONTEXT = "#2a78d6", "#898781"   # observer's reads; the driver's ground truth


def load(path):
    with open(path, newline="") as handle:
        return list(csv.DictReader(handle))


folder = Path(sys.argv[1])
truth = load(folder / "truth.csv")
poll = load(folder / "poll.csv")

events = [(int(r["abs_ns"]), r["phase"], int(r["level"])) for r in truth]
samples = [(int(r["abs_ns"]), int(r["count"]), int(r["errno"])) for r in poll]
t0 = min(events[0][0], samples[0][0])

# Ground truth as a step function in milliseconds from the start.
step_x, step_y, cur = [], [], 0
for ts, phase, level in events:
    x = (ts - t0) / 1e6
    step_x.append(x); step_y.append(cur)
    cur = level if phase == "plateau" else 0
    step_x.append(x); step_y.append(cur)
step_x.append((samples[-1][0] - t0) / 1e6); step_y.append(cur)

obs_x = [(ts - t0) / 1e6 for ts, _, _ in samples]
obs_y = [c for _, c, _ in samples]

plt.rcParams.update({"font.family": ["Segoe UI", "DejaVu Sans"], "font.size": 10.5})
fig, ax = plt.subplots(figsize=(10, 4.6), dpi=170)
fig.patch.set_facecolor(SURFACE)
ax.set_facecolor(SURFACE)

ax.plot(step_x, step_y, color=CONTEXT, linewidth=3.2, solid_joinstyle="round",
        solid_capstyle="round", zorder=2, alpha=0.9)
ax.plot(obs_x, obs_y, color=ACCENT, linewidth=1.3, zorder=3)

ax.set_xlim(0, (events[-1][0] - t0) / 1e6 + 200)
ax.set_ylim(-4, 72)
ax.set_yticks([0, 10, 20, 30, 40, 50, 60, 64])
ax.grid(axis="y", color=GRID, linewidth=0.8)
ax.set_axisbelow(True)
ax.tick_params(colors=MUTED, length=0, labelsize=10)
for side in ("top", "right", "left"):
    ax.spines[side].set_visible(False)
ax.spines["bottom"].set_color(BASELINE)
ax.set_xlabel("Time (ms)", color=SECONDARY, labelpad=8)
ax.set_ylabel("Events outstanding in the driver's queue", color=SECONDARY, labelpad=8)

fig.suptitle("An observer in a separate domain recovers the driver's queue occupancy",
             x=0.065, y=0.975, ha="left", color=INK, fontsize=14.5, fontweight="bold")
fig.legend(handles=[Line2D([], [], color=CONTEXT, linewidth=3.2,
                           label="Driver's true occupancy (ground truth)"),
                    Line2D([], [], color=ACCENT, linewidth=1.6,
                           label="Observer's cross-domain counter reads")],
           loc="upper left", bbox_to_anchor=(0.062, 0.93), ncol=2, frameon=False,
           labelcolor=SECONDARY, fontsize=10, handlelength=2.2, columnspacing=2.0)
fig.text(0.065, 0.02, "Artemisia, Intel DLB 2.0 · observer and driver in separate "
         "scheduling domains · dlb_get_xstats, ~0.64 us/read · 11,272/11,272 plateau "
         "samples exact", color=MUTED, fontsize=9.3, ha="left")
fig.subplots_adjust(left=0.065, right=0.985, top=0.80, bottom=0.145)
fig.savefig(folder / "occupancy-recovered.png", facecolor=SURFACE)
print("wrote", folder / "occupancy-recovered.png")
