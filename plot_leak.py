"""Plot the leakage demonstration (experiment 5, leakage step).

Usage: python plot_leak.py RESULT_DIR
Left panel: one example occupancy trace per workload class, as the observer sees it
(leaky condition). Right panel: classification accuracy per condition against chance.
Writes RESULT_DIR/leak-classification.png.
"""
import csv
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

SURFACE, INK, SECONDARY, MUTED = "#fcfcfb", "#0b0b0b", "#52514e", "#898781"
GRID, BASELINE = "#e1e0d9", "#c3c2b7"
ACCENT = "#2a78d6"
CLASS_COLOR = {"light": "#898781", "heavy": "#2a78d6", "bursty": "#c8781e", "ramp": "#3f8f5b"}
CLASSES = ["light", "heavy", "bursty", "ramp"]


def load(path):
    with open(path, newline="") as handle:
        return list(csv.DictReader(handle))


folder = Path(sys.argv[1])
plt.rcParams.update({"font.family": ["Segoe UI", "DejaVu Sans"], "font.size": 10.5})
fig, (axL, axR) = plt.subplots(1, 2, figsize=(11, 4.6), dpi=170,
                               gridspec_kw={"width_ratios": [1.5, 1]})
fig.patch.set_facecolor(SURFACE)

# Left: one example trace per class (leaky condition).
axL.set_facecolor(SURFACE)
for cls, name in enumerate(CLASSES):
    rows = load(folder / ("leak-leaky-c%d-t1.csv" % cls))
    t0 = int(rows[0]["abs_ns"])
    xs = [(int(r["abs_ns"]) - t0) / 1e6 for r in rows]
    ys = [int(r["count"]) for r in rows]
    axL.plot(xs, ys, color=CLASS_COLOR[name], linewidth=1.7, solid_capstyle="round",
             label=name)
axL.set_xlim(0, 650)
axL.set_ylim(-4, 70)
axL.set_yticks([0, 16, 32, 48, 64])
axL.grid(axis="y", color=GRID, linewidth=0.8)
axL.set_axisbelow(True)
axL.tick_params(colors=MUTED, length=0, labelsize=10)
for side in ("top", "right", "left"):
    axL.spines[side].set_visible(False)
axL.spines["bottom"].set_color(BASELINE)
axL.set_xlabel("Time (ms)", color=SECONDARY, labelpad=8)
axL.set_ylabel("Queue occupancy the observer reads", color=SECONDARY, labelpad=8)
axL.set_title("What the observer sees (one trace per secret class)", loc="left",
              color=SECONDARY, fontsize=11, pad=10)
axL.legend(loc="upper right", frameon=False, fontsize=9, labelcolor=SECONDARY,
           ncol=2, handlelength=1.6, columnspacing=1.2)

# Right: classification accuracy per condition.
summary = {r["condition"]: r for r in load(folder / "leak_summary.csv")}
order = ["leaky", "blind", "padded"]
labels = {"leaky": "Leaky\n(reads victim)", "blind": "Blind\n(reads other queue)",
          "padded": "Padded\n(mitigation)"}
accs = [float(summary[c]["accuracy_pct"]) for c in order]
chance = float(summary[order[0]]["chance_pct"])
axR.set_facecolor(SURFACE)
bars = axR.bar(range(len(order)), accs, width=0.62,
               color=[ACCENT, MUTED, MUTED], zorder=3)
axR.axhline(chance, color="#b03a2e", linewidth=1.4, linestyle=(0, (4, 3)), zorder=2)
axR.annotate("chance (25%)", (len(order) - 0.5, chance), xytext=(0, 4),
             textcoords="offset points", ha="right", color="#b03a2e", fontsize=9)
for i, a in enumerate(accs):
    axR.annotate("%.0f%%" % a, (i, a), xytext=(0, 3), textcoords="offset points",
                 ha="center", color=INK, fontsize=10.5, fontweight="bold")
axR.set_xticks(range(len(order)))
axR.set_xticklabels([labels[c] for c in order], color=SECONDARY, fontsize=9.5)
axR.set_ylim(0, 108)
axR.set_yticks([0, 25, 50, 75, 100])
axR.grid(axis="y", color=GRID, linewidth=0.8)
axR.set_axisbelow(True)
axR.tick_params(colors=MUTED, length=0, labelsize=10)
for side in ("top", "right", "left"):
    axR.spines[side].set_visible(False)
axR.spines["bottom"].set_color(BASELINE)
axR.set_ylabel("Class recovered (%)", color=SECONDARY, labelpad=8)
axR.set_title("Four-way classification accuracy", loc="left", color=SECONDARY, fontsize=11, pad=10)

fig.suptitle("Reading a neighbor's queue occupancy recovers its workload; padding stops it",
             x=0.045, y=0.975, ha="left", color=INK, fontsize=14, fontweight="bold")
fig.text(0.045, 0.02, "Artemisia, Intel DLB 2.0 · observer and victim in separate "
         "scheduling domains · 20 trials per class · nearest-centroid, leave-one-out",
         color=MUTED, fontsize=9.3, ha="left")
fig.subplots_adjust(left=0.065, right=0.985, top=0.80, bottom=0.17, wspace=0.22)
fig.savefig(folder / "leak-classification.png", facecolor=SURFACE)
print("wrote", folder / "leak-classification.png")
