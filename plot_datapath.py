"""Annotated Intel DLB 2.0 datapath figure for the writeup.

Boxes are the documented pipeline (patent / spec / driver source); the numbered
pins are findings we established by measurement on the device. Pure matplotlib,
no data inputs. Writes datapath.png next to this script.

Usage: python plot_datapath.py
"""
import textwrap

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Circle, FancyArrowPatch, FancyBboxPatch

# House style shared with plot_lb.py / plot_5b.py
SURFACE, INK, SECONDARY, MUTED = "#fcfcfb", "#0b0b0b", "#52514e", "#898781"
GRID = "#e1e0d9"
BLUE, AMBER, RED = "#2a78d6", "#c8781e", "#b03a2e"
GRAY, GRAY_FILL = "#6f6e6a", "#f1f0eb"
DOMAIN_FILL, COUNT_FILL, RED_FILL = "#f5f8fd", "#eef4fc", "#faecea"

plt.rcParams.update({"font.family": ["Segoe UI", "DejaVu Sans"]})
fig, ax = plt.subplots(figsize=(13.6, 8.5), dpi=200)
fig.patch.set_facecolor(SURFACE)
ax.set_facecolor(SURFACE)
ax.set_xlim(0, 16)
ax.set_ylim(0, 10)
ax.axis("off")


def rbox(x, y, w, h, label, edge=BLUE, fill="white", fs=8.4, tcol=INK, lw=1.7):
    ax.add_patch(FancyBboxPatch((x, y), w, h, boxstyle="round,pad=0.015,rounding_size=0.09",
                 linewidth=lw, edgecolor=edge, facecolor=fill, zorder=3))
    ax.text(x + w / 2, y + h / 2, label, ha="center", va="center", fontsize=fs,
            color=tcol, linespacing=1.3, zorder=4)


def arrow(x1, y1, x2, y2, color=SECONDARY, lw=1.9, ls="-", ms=13, z=2):
    ax.add_patch(FancyArrowPatch((x1, y1), (x2, y2), arrowstyle="-|>", mutation_scale=ms,
                 lw=lw, color=color, linestyle=ls, shrinkA=0, shrinkB=0, zorder=z))


def pin(x, y, n, color=AMBER, r=0.23):
    ax.add_patch(Circle((x, y), r, facecolor=color, edgecolor="white", lw=1.6, zorder=7))
    ax.text(x, y, str(n), ha="center", va="center", color="white", fontsize=9.5,
            weight="bold", zorder=8)


# ---- title ---------------------------------------------------------------
ax.text(0.25, 9.58, "Inside the Intel DLB 2.0: the dispatch datapath, and what our "
        "measurements established", ha="left", va="center", fontsize=14.5, color=INK, weight="bold")
ax.text(0.25, 9.16, "4th-gen Xeon (Sapphire Rapids) · dlb2 driver 8.14.0 · boxes are the "
        "documented pipeline; numbered pins are findings measured on the device",
        ha="left", va="center", fontsize=9.6, color=SECONDARY)


# ---- legend --------------------------------------------------------------
def swatch(x, color, label):
    ax.add_patch(FancyBboxPatch((x, 8.60), 0.36, 0.22, boxstyle="round,pad=0.01,rounding_size=0.05",
                 linewidth=1.7, edgecolor=color, facecolor="white", zorder=3))
    ax.text(x + 0.50, 8.71, label, ha="left", va="center", fontsize=8.8, color=SECONDARY)


swatch(0.27, BLUE, "Documented structure (patent · spec · driver source)")
swatch(6.55, AMBER, "Behavior we measured")
swatch(9.95, RED, "Security-relevant channel we demonstrated")

# ---- scheduling domain A (the datapath) ----------------------------------
ax.add_patch(FancyBboxPatch((2.40, 6.02), 11.15, 1.98, boxstyle="round,pad=0.02,rounding_size=0.10",
             linewidth=1.5, edgecolor=BLUE, facecolor=DOMAIN_FILL, zorder=1))
ax.text(2.58, 8.14, "Scheduling domain A — a normal application (producer + workers)",
        ha="left", va="center", fontsize=9.2, color=BLUE, weight="bold")

yb, H = 6.35, 1.25
yc = yb + H / 2
rbox(0.25, yb, 1.80, H, "Producer\nthread(s)", edge=GRAY, fill=GRAY_FILL)
rbox(2.54, yb, 1.60, H, "Producer\nport (PP)\nMMIO portal", fs=8.0)
rbox(4.63, yb, 1.85, H, "Load-balanced\nqueue\nunordered /\nordered / atomic", fs=7.7)
rbox(6.97, yb, 2.15, H, "Reorder buffer +\nsequence numbers\n2×16 slots · 64–1024\n"
     "scheduled-event limit", fs=7.5)
rbox(9.61, yb, 1.75, H, "Scheduler /\narbiter\ncredits · inflight", fs=7.9)
rbox(11.85, yb, 1.60, H, "Consumer\nport (CP)\nMMIO portal", fs=8.0)
rbox(13.94, yb, 1.80, H, "Worker\nthread(s)", edge=GRAY, fill=GRAY_FILL)

for x1, x2 in [(2.05, 2.54), (4.14, 4.63), (6.48, 6.97), (9.12, 9.61), (11.36, 11.85), (13.45, 13.94)]:
    arrow(x1, yc, x2, yc)

# ---- device counters + taps ----------------------------------------------
rbox(7.40, 4.70, 3.80, 1.00, "Device counters — read via dlb_get_xstats\n"
     "queue inflight · limit · waiting · port inflight", edge=BLUE, fill=COUNT_FILL, fs=8.0)
arrow(8.04, yb, 8.04, 5.70, color=MUTED, lw=1.5, ls=(0, (4, 3)), ms=11)
arrow(10.49, yb, 10.49, 5.70, color=MUTED, lw=1.5, ls=(0, (4, 3)), ms=11)

# ---- scheduling domain B (attacker) + the leak channel -------------------
ax.add_patch(FancyBboxPatch((0.40, 4.52), 4.75, 1.34, boxstyle="round,pad=0.02,rounding_size=0.10",
             linewidth=1.5, edgecolor=RED, facecolor=RED_FILL, zorder=1))
ax.text(0.56, 6.00, "Scheduling domain B — attacker / observer", ha="left", va="center",
        fontsize=9.0, color=RED, weight="bold")
rbox(0.70, 4.78, 3.05, 0.82, "Observer process\n(separate domain)", edge=RED, fs=8.2)
arrow(7.40, 5.20, 3.78, 5.20, color=RED, lw=2.0, ms=14, z=5)
ax.text(5.59, 5.56, "reads victim's queue occupancy\n(no domain-ownership check)", ha="center",
        va="center", fontsize=7.8, color=RED, linespacing=1.2)
pin(5.59, 5.20, 3, color=RED)

# ---- pins on the datapath ------------------------------------------------
pin(7.10, 7.48, 1)
pin(8.95, 7.48, 2)
pin(2.42, 6.38, 4)
pin(10.70, 7.48, 5)

# ---- numbered key --------------------------------------------------------
ax.plot([0.3, 15.7], [4.15, 4.15], color=GRID, lw=1.0, zorder=1)


def key_item(x, y, n, color, tag, body, wrap=82):
    pin(x, y, n, color=color, r=0.20)
    ax.text(x + 0.40, y + 0.02, tag, ha="left", va="center", fontsize=8.6, color=INK, weight="bold")
    ax.text(x + 0.40, y - 0.30, "\n".join(textwrap.wrap(body, wrap)), ha="left", va="top",
            fontsize=8.1, color=SECONDARY, linespacing=1.28)


key_item(0.55, 3.70, 1, AMBER, "Exp 1–4 · Reorder & delivery limit",
         "Ordered results wait behind the oldest unfinished event; delivery stops at the "
         "scheduled-event limit (delivered = min of offered and limit).")
key_item(0.55, 2.45, 2, AMBER, "Exp 5c · Reconfiguration",
         "An in-use sequence-number group is protected from reconfiguration; an idle group can "
         "be changed device-wide without privilege.")
key_item(0.55, 1.20, 3, RED, "Exp 5a + leak demo · Confidentiality channel",
         "A separate domain reads the victim's queue occupancy through the counters — 100% "
         "waveform and workload-class recovery; padding mitigates.")
key_item(8.35, 3.70, 4, AMBER, "Exp 5b · Timing isolation",
         "A saturating neighbor does not slow the victim's enqueue-to-dequeue path; there is no "
         "timing-contention channel.")
key_item(8.35, 2.45, 5, AMBER, "Performance · Dispatch path",
         "Hardware dispatch holds p99 near 1 µs where a locked queue reaches 250–900 µs; "
         "the benefit is tail latency, not throughput.")

ax.text(0.3, 0.42, "Figure: synthesized from the DLB 2.0 patent and driver source (structure) and "
        "our measurements on Artemisia (findings). See PLAN_REVIEW.md.",
        ha="left", va="center", fontsize=8.0, color=MUTED)

fig.subplots_adjust(left=0.006, right=0.994, top=0.994, bottom=0.006)
fig.savefig("datapath.png", facecolor=SURFACE)
print("wrote datapath.png")
