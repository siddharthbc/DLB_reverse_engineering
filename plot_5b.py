"""Plot experiment 5b: victim latency distribution under each attacker condition.

Usage: python plot_5b.py RESULT_DIR
Reads RESULT_DIR/lat-{baseline,dlb,cpu}-rep*.csv and writes
RESULT_DIR/latency-under-contention.png (overlaid CDFs).
"""
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

SURFACE, INK, SECONDARY, MUTED = "#fcfcfb", "#0b0b0b", "#52514e", "#898781"
GRID, BASELINE = "#e1e0d9", "#c3c2b7"
# three conditions; hues chosen well separated in hue and lightness
COLORS = {"baseline": "#52514e", "dlb": "#2a78d6", "cpu": "#c8781e"}
LABEL = {"baseline": "Attacker idle (baseline)",
         "dlb": "Attacker DLB flood (separate domain)",
         "cpu": "Attacker CPU-only load (control)"}


def load(folder, cond):
    vals = []
    for f in sorted(folder.glob("lat-%s-rep*.csv" % cond)):
        with open(f, newline="") as handle:
            next(handle, None)
            vals += [int(x) for x in handle if x.strip()]
    return sorted(vals)


folder = Path(sys.argv[1])
plt.rcParams.update({"font.family": ["Segoe UI", "DejaVu Sans"], "font.size": 10.5})
fig, ax = plt.subplots(figsize=(10, 4.8), dpi=170)
fig.patch.set_facecolor(SURFACE)
ax.set_facecolor(SURFACE)

for cond in ("baseline", "dlb", "cpu"):
    s = load(folder, cond)
    if not s:
        continue
    n = len(s)
    # Downsample the CDF to ~600 points for a light vector.
    step = max(1, n // 600)
    xs = [s[i] for i in range(0, n, step)]
    ys = [i / (n - 1) for i in range(0, n, step)]
    lw = 3.0 if cond == "baseline" else 1.6
    ax.plot(xs, ys, color=COLORS[cond], linewidth=lw, solid_capstyle="round",
            zorder=2 if cond == "baseline" else 3, alpha=0.95)

ax.set_xlim(1400, 2100)
ax.set_ylim(0, 1.0)
ax.set_yticks([0, 0.25, 0.5, 0.75, 1.0])
ax.set_yticklabels(["0", "25", "50", "75", "100"])
ax.grid(axis="y", color=GRID, linewidth=0.8)
ax.set_axisbelow(True)
ax.tick_params(colors=MUTED, length=0, labelsize=10)
for side in ("top", "right", "left"):
    ax.spines[side].set_visible(False)
ax.spines["bottom"].set_color(BASELINE)
ax.set_xlabel("Victim round-trip latency (ns)", color=SECONDARY, labelpad=8)
ax.set_ylabel("Percentile", color=SECONDARY, labelpad=8)

fig.suptitle("A busy neighbor speeds the victim's latency, rather than slowing it",
             x=0.065, y=0.975, ha="left", color=INK, fontsize=14.5, fontweight="bold")
fig.legend(handles=[Line2D([], [], color=COLORS[c], linewidth=2.4, label=LABEL[c])
                    for c in ("baseline", "dlb", "cpu")],
           loc="upper left", bbox_to_anchor=(0.062, 0.93), ncol=1, frameon=False,
           labelcolor=SECONDARY, fontsize=9.8, handlelength=2.0)
fig.text(0.065, 0.02, "Artemisia, Intel DLB 2.0 · victim and attacker in separate "
         "scheduling domains, separate cores · 1,000,000 samples per condition · both "
         "loads shift latency lower, not higher (no contention slowdown)", color=MUTED,
         fontsize=9.3, ha="left")
fig.subplots_adjust(left=0.07, right=0.985, top=0.80, bottom=0.145)
fig.savefig(folder / "latency-under-contention.png", facecolor=SURFACE)
print("wrote", folder / "latency-under-contention.png")
