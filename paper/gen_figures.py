#!/usr/bin/env python3
"""Generate all publication-quality figures for the DLB paper from raw data."""
import csv, os, sys, glob
import numpy as np
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib.patches import FancyBboxPatch, FancyArrowPatch
import matplotlib.patches as mpatches

RESULTS = os.path.join(os.path.dirname(__file__), '..', 'smoke_results')
OUTDIR = os.path.join(os.path.dirname(__file__), 'figures')
os.makedirs(OUTDIR, exist_ok=True)

plt.rcParams.update({
    'font.family': 'serif',
    'font.size': 10,
    'axes.labelsize': 11,
    'axes.titlesize': 11,
    'legend.fontsize': 9,
    'xtick.labelsize': 9,
    'ytick.labelsize': 9,
    'lines.linewidth': 1.8,
    'lines.markersize': 6,
    'figure.dpi': 300,
    'savefig.bbox': 'tight',
    'savefig.pad_inches': 0.05,
})
COLORS = ['#257de0', '#e76624', '#00a888', '#6a4ce2', '#ee7fac', '#008a17', '#ec4647']

def read_csv(path):
    with open(path) as f:
        reader = csv.DictReader(f)
        return list(reader)

def parse_median(s):
    """Parse '23.54 (23.49-23.66)' → 23.54"""
    return float(s.strip().split(' ')[0]) if s.strip() else None

# ============================================================
# FIGURE 1: DLB Datapath Architecture Diagram
# ============================================================
def fig_datapath():
    fig, ax = plt.subplots(figsize=(7.0, 3.7))
    ax.set_xlim(0, 16.0)
    ax.set_ylim(0, 7.3)
    ax.axis('off')

    def box(x, y, w, h, label, color='#e8edf3', ec='#333', lw=1.3, fs=10):
        r = FancyBboxPatch((x, y), w, h, boxstyle='round,pad=0.08',
                           facecolor=color, edgecolor=ec, linewidth=lw)
        ax.add_patch(r)
        lines = label.split('\n')
        for i, line in enumerate(lines):
            ax.text(x + w / 2, y + h / 2 + (len(lines) / 2 - i - 0.5) * 0.40,
                    line, ha='center', va='center', fontsize=fs,
                    fontweight='bold' if i == 0 else 'normal')

    def arrow(x1, y1, x2, y2, color='#333', style='->', lw=1.5):
        ax.annotate('', xy=(x2, y2), xytext=(x1, y1),
                    arrowprops=dict(arrowstyle=style, color=color, lw=lw))

    # Main dispatch row (centered at y=3.5)
    box(0.2, 3.0, 2.0, 1.0, 'Producer\nPort')
    box(2.7, 3.0, 1.9, 1.0, 'Input\nQueue')
    box(5.1, 2.7, 2.4, 1.6, 'Scheduling\nEngine', color='#dde8f5')
    box(8.0, 3.0, 2.1, 1.0, 'Consumer\nPorts')
    # Forward stage: reorder (upper) and direct (lower)
    box(10.7, 4.7, 2.0, 1.0, 'Reorder\nBuffer')
    box(10.7, 3.0, 2.0, 1.0, 'Direct\nForward')
    box(13.3, 3.0, 2.4, 1.0, 'Downstream\nQueue')

    # LOCKID table above the engine (atomic dispatch)
    box(5.3, 5.3, 2.0, 0.9, 'LOCKID\nTable', fs=9)
    # Credits below the input queue
    box(2.7, 1.3, 1.9, 0.85, 'Credits\n(private)', color='#e8f5e8', fs=9)

    # Counter interface (red dashed) under the engine
    r = FancyBboxPatch((4.4, 0.2), 3.8, 0.95, boxstyle='round,pad=0.08',
                       facecolor='#fff0f0', edgecolor='#cc3333', linewidth=1.6,
                       linestyle='dashed')
    ax.add_patch(r)
    ax.text(6.3, 0.90, 'Counter Interface', ha='center', va='center',
            fontsize=10, fontweight='bold', color='#cc3333')
    ax.text(6.3, 0.48, '(cross-domain readable)', ha='center', va='center',
            fontsize=9, color='#cc3333')

    # Dispatch-row arrows
    arrow(2.2, 3.5, 2.7, 3.5)
    arrow(4.6, 3.5, 5.1, 3.5)
    arrow(7.5, 3.5, 8.0, 3.5)
    # Credits -> input queue
    arrow(3.65, 2.15, 3.65, 3.0, color='#555', lw=1.0)
    # Engine -> LOCKID (atomic lookup)
    arrow(6.3, 4.3, 6.3, 5.3)
    ax.text(5.1, 4.85, 'atomic\nlookup', fontsize=9, ha='right', va='center', color='#555')
    # Consumer -> reorder / direct
    arrow(10.1, 3.9, 10.7, 4.9)
    arrow(10.1, 3.4, 10.7, 3.5)
    ax.text(10.15, 4.55, 'ordered', fontsize=9, ha='left', color='#555')
    ax.text(10.15, 2.75, 'unord./dir.', fontsize=9, ha='left', color='#555')
    # Reorder / direct -> downstream
    arrow(12.7, 5.0, 13.3, 3.9)
    arrow(12.7, 3.5, 13.3, 3.5)
    # Counter interface dashed arrow up into the engine
    ax.annotate('', xy=(6.3, 2.7), xytext=(6.3, 1.15),
                arrowprops=dict(arrowstyle='->', color='#cc3333', lw=1.2,
                                linestyle='dashed'))

    # Stage labels with brackets
    ax.text(4.3, 6.9, 'Dispatch (load-balanced)', fontsize=10,
            ha='center', va='center', fontstyle='italic', color='#333')
    ax.annotate('', xy=(9.2, 6.6), xytext=(0.5, 6.6),
                arrowprops=dict(arrowstyle='-', color='#aaa', lw=0.8))
    ax.text(12.8, 6.9, 'Forward (ordered)', fontsize=10,
            ha='center', va='center', fontstyle='italic', color='#333')
    ax.annotate('', xy=(15.7, 6.6), xytext=(10.4, 6.6),
                arrowprops=dict(arrowstyle='-', color='#aaa', lw=0.8))

    fig.savefig(os.path.join(OUTDIR, 'fig_datapath.pdf'))
    plt.close(fig)
    print('  fig_datapath.pdf')


# ============================================================
# FIGURE 2: Scheduled-Event Limit Sweep (Exp 4)
# ============================================================
def fig_exp4_sweep():
    rows = read_csv(os.path.join(RESULTS, 'artemisia-dlb-window-G1JnFH', 'summary.csv'))

    ordered_hold = [(int(r['offered']), int(r['delivered_to_workers']))
                    for r in rows if r['mode'] == 'ordered' and r['event0'] == 'hold']
    unordered_hold = [(int(r['offered']), int(r['delivered_to_workers']))
                      for r in rows if r['mode'] == 'unordered' and r['event0'] == 'hold']
    ordered_imm = [(int(r['offered']), int(r['delivered_to_workers']))
                   for r in rows if r['mode'] == 'ordered' and r['event0'] == 'immediate']

    fig, ax = plt.subplots(figsize=(3.4, 2.4))
    for data, label, color, marker, ls in [
        (ordered_hold, 'Ordered (event 0 held)', COLORS[0], 'o', '-'),
        (unordered_hold, 'Unordered (event 0 held)', COLORS[1], 's', '-'),
        (ordered_imm, 'Ordered (immediate)', COLORS[2], '^', '--'),
    ]:
        x, y = zip(*sorted(data))
        ax.plot(x, y, marker=marker, color=color, label=label, linestyle=ls, markersize=6)

    ax.axhline(64, color='#999', linestyle=':', linewidth=0.8, label='limit = 64')
    ax.set_xlabel('Events Offered')
    ax.set_ylabel('Events Delivered to Workers')
    ax.set_ylim(0, 100)
    ax.legend(fontsize=9, loc='upper left')
    ax.grid(True, alpha=0.3)
    fig.savefig(os.path.join(OUTDIR, 'fig_exp4_sweep.pdf'))
    plt.close(fig)
    print('  fig_exp4_sweep.pdf')


# ============================================================
# FIGURE 3: SN Reconfiguration (Exp 5c)
# ============================================================
def fig_sn_reconfig():
    phases = {}
    for d in ['1-before', '2-changed', '3-other-group', '4-restored']:
        path = os.path.join(RESULTS, 'artemisia-dlb-sn-mLxJrR', d, 'summary.csv')
        rows = read_csv(path)
        phases[d] = [(int(r['offered']), int(r['delivered_to_workers'])) for r in rows]

    fig, ax = plt.subplots(figsize=(3.4, 2.4))
    labels = [
        ('1-before', 'Before (SN=64)', COLORS[0], 'o', '-'),
        ('2-changed', 'Reconfig (SN=128)', COLORS[1], 's', '-'),
        ('3-other-group', 'Other group (SN=64)', '#999', 'D', ':'),
        ('4-restored', 'Restored (SN=64)', COLORS[2], '^', '--'),
    ]
    for key, label, color, marker, ls in labels:
        x, y = zip(*sorted(phases[key]))
        ax.plot(x, y, marker=marker, color=color, label=label, linestyle=ls, markersize=6)

    ax.axhline(64, color=COLORS[0], linestyle=':', linewidth=0.6, alpha=0.5)
    ax.axhline(128, color=COLORS[1], linestyle=':', linewidth=0.6, alpha=0.5)
    ax.set_xlabel('Events Offered')
    ax.set_ylabel('Events Delivered to Workers')
    ax.set_ylim(0, 175)
    ax.legend(fontsize=9, loc='upper left')
    ax.grid(True, alpha=0.3)
    fig.savefig(os.path.join(OUTDIR, 'fig_sn_reconfig.pdf'))
    plt.close(fig)
    print('  fig_sn_reconfig.pdf')


# ============================================================
# FIGURE 4: Patched Scheduled-Event Limit Sweep
# ============================================================
def fig_patched_limit():
    limit_dirs = {
        'limit-unset': ('Default (64)', COLORS[0], 'o'),
        'limit-48': ('Patched (48)', COLORS[1], 's'),
        'limit-32': ('Patched (32)', COLORS[2], '^'),
        'limit-16': ('Patched (16)', COLORS[3], 'D'),
    }
    fig, ax = plt.subplots(figsize=(3.4, 2.4))
    for d, (label, color, marker) in limit_dirs.items():
        path = os.path.join(RESULTS, 'artemisia-dlb-limit-lJIX09', d, 'summary.csv')
        rows = read_csv(path)
        data = [(int(r['offered']), int(r['delivered_to_workers'])) for r in rows]
        x, y = zip(*sorted(data))
        ax.plot(x, y, marker=marker, color=color, label=label, linestyle='-', markersize=6)

    for lim, c in [(64, COLORS[0]), (48, COLORS[1]), (32, COLORS[2]), (16, COLORS[3])]:
        ax.axhline(lim, color=c, linestyle=':', linewidth=0.5, alpha=0.4)

    ax.set_xlabel('Events Offered')
    ax.set_ylabel('Events Delivered to Workers')
    ax.set_ylim(0, 100)
    ax.legend(fontsize=9, loc='upper left')
    ax.grid(True, alpha=0.3)
    fig.savefig(os.path.join(OUTDIR, 'fig_patched_limit.pdf'))
    plt.close(fig)
    print('  fig_patched_limit.pdf')


# ============================================================
# FIGURE 5: Credit Allocation vs Accepted Events (Exp 6)
# ============================================================
def fig_credits():
    rows = read_csv(os.path.join(RESULTS, 'exp6-full', 'exp6.csv'))
    credits_set = sorted(set(int(r['credits']) for r in rows))

    ordered = {}
    directed = {}
    for r in rows:
        c = int(r['credits'])
        a = int(r['accepted'])
        qt = r['queue_type']
        d = ordered if qt == 'ordered' else directed
        d.setdefault(c, []).append(a)

    fig, ax = plt.subplots(figsize=(3.4, 2.4))
    # Perfect line
    ax.plot([0, 2200], [0, 2200], 'k--', linewidth=0.8, alpha=0.4, label='accepted = credits')

    for d, label, color, marker in [
        (ordered, 'Ordered', COLORS[0], 'o'),
        (directed, 'Directed', COLORS[1], 's'),
    ]:
        xs = sorted(d.keys())
        ys = [np.mean(d[x]) for x in xs]
        ax.plot(xs, ys, marker=marker, color=color, label=label, markersize=5)

    ax.set_xlabel('Credit Allocation')
    ax.set_ylabel('Events Accepted')
    ax.set_xlim(0, 2200)
    ax.set_ylim(0, 2200)
    ax.legend(fontsize=9)
    ax.grid(True, alpha=0.3)
    fig.savefig(os.path.join(OUTDIR, 'fig_credits.pdf'))
    plt.close(fig)
    print('  fig_credits.pdf')


# ============================================================
# FIGURE 6: Cross-Domain Occupancy Recovery (Exp 5a)
# ============================================================
def fig_exp5a():
    path = os.path.join(RESULTS, 'artemisia-dlb-share-5a-srA6lG', 'correlation.csv')
    observed = []
    true_level = []
    with open(path) as f:
        reader = csv.DictReader(f)
        for i, r in enumerate(reader):
            if i >= 12000:
                break
            observed.append(int(r['observed_count']))
            true_level.append(int(r['true_level']))

    # Downsample for plotting
    step = 10
    obs_ds = observed[::step]
    true_ds = true_level[::step]
    xs = np.arange(len(obs_ds)) * step

    fig, ax = plt.subplots(figsize=(3.4, 2.2))
    ax.fill_between(xs, 0, true_ds, alpha=0.15, color=COLORS[0], step='post', label="Victim's true level")
    ax.step(xs, true_ds, where='post', color=COLORS[0], linewidth=1.2, alpha=0.7)
    ax.scatter(xs, obs_ds, s=0.3, color=COLORS[1], alpha=0.6, label="Observer's reading", zorder=3)

    ax.set_xlabel('Sample Index')
    ax.set_ylabel('Inflight Count')
    ax.set_ylim(-2, 70)
    ax.legend(fontsize=9, loc='upper right', markerscale=8)
    ax.grid(True, alpha=0.3)
    fig.savefig(os.path.join(OUTDIR, 'fig_exp5a.pdf'))
    plt.close(fig)
    print('  fig_exp5a.pdf')


# ============================================================
# FIGURE 7: Realistic Victim Occupancy Signatures (Exp 10)
# ============================================================
def fig_exp10_traces():
    profiles = {
        'web': ('p0', COLORS[0]),
        'batch': ('p1', COLORS[1]),
        'stream': ('p2', COLORS[2]),
        'ramp': ('p3', COLORS[3]),
    }
    fig, axes = plt.subplots(2, 2, figsize=(3.4, 2.8), sharex=True, sharey=True)
    axes = axes.flatten()

    for idx, (name, (pid, color)) in enumerate(profiles.items()):
        ax = axes[idx]
        path = os.path.join(RESULTS, 'exp10-full', f'exp10-leaky-{pid}-t1.csv')
        counts = []
        with open(path) as f:
            reader = csv.DictReader(f)
            for r in reader:
                counts.append(int(r['count']))
        # Take first 5000 samples, downsample by 5
        counts = counts[:5000:5]
        ax.plot(range(len(counts)), counts, color=color, linewidth=0.6, alpha=0.8)
        ax.set_title(name, fontsize=10, fontweight='bold')
        ax.set_ylim(-2, 55)
        ax.grid(True, alpha=0.2)
        if idx >= 2:
            ax.set_xlabel('Sample', fontsize=9)
        if idx % 2 == 0:
            ax.set_ylabel('Count', fontsize=9)

    fig.tight_layout(h_pad=0.8, w_pad=0.5)
    fig.savefig(os.path.join(OUTDIR, 'fig_exp10_traces.pdf'))
    plt.close(fig)
    print('  fig_exp10_traces.pdf')


# ============================================================
# FIGURE 8: Padded vs Unpadded Traces
# ============================================================
def fig_padded_vs_unpadded():
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(3.4, 1.8), sharey=True)

    # Leaky trace (batch profile shows clear pattern)
    path = os.path.join(RESULTS, 'exp10-full', 'exp10-leaky-p1-t1.csv')
    counts = []
    with open(path) as f:
        reader = csv.DictReader(f)
        for r in reader:
            counts.append(int(r['count']))
    counts = counts[:5000:5]
    ax1.plot(range(len(counts)), counts, color=COLORS[0], linewidth=0.6)
    ax1.set_title('Leaky (batch)', fontsize=10)
    ax1.set_ylabel('Count', fontsize=9)
    ax1.set_xlabel('Sample', fontsize=9)
    ax1.set_ylim(-2, 60)
    ax1.grid(True, alpha=0.2)

    # Padded trace
    path = os.path.join(RESULTS, 'exp10-full', 'exp10-padded-p1-t1.csv')
    counts = []
    with open(path) as f:
        reader = csv.DictReader(f)
        for r in reader:
            counts.append(int(r['count']))
    counts = counts[:5000:5]
    ax2.plot(range(len(counts)), counts, color=COLORS[1], linewidth=0.6)
    ax2.set_title('Padded (batch)', fontsize=10)
    ax2.set_xlabel('Sample', fontsize=9)
    ax2.set_ylim(-2, 60)
    ax2.grid(True, alpha=0.2)

    fig.tight_layout(w_pad=0.3)
    fig.savefig(os.path.join(OUTDIR, 'fig_padded_unpadded.pdf'))
    plt.close(fig)
    print('  fig_padded_unpadded.pdf')


# ============================================================
# FIGURE 9: Classification Accuracy
# ============================================================
def fig_classify():
    fig, ax = plt.subplots(figsize=(3.4, 2.0))
    cats = ['Leaky', 'Blind', 'Padded']
    static = [100.0, 25.0, 26.2]
    realistic = [100.0, 25.0, 19.2]
    x = np.arange(len(cats))
    w = 0.3
    ax.bar(x - w/2, static, w, label='Static', color=COLORS[0])
    ax.bar(x + w/2, realistic, w, label='Realistic (Exp 10)', color=COLORS[1])
    ax.axhline(25, color='#999', linestyle=':', linewidth=0.8, label='Chance (25%)')
    ax.set_xticks(x)
    ax.set_xticklabels(cats)
    ax.set_ylabel('Accuracy (%)')
    ax.set_ylim(0, 118)
    ax.legend(fontsize=9, loc='upper right')
    ax.grid(True, axis='y', alpha=0.3)
    # Value labels (diverge left/right so equal-height bars don't overprint)
    for i in range(3):
        ax.text(x[i]-w/2, static[i]+2, f'{static[i]:.1f}', ha='right', fontsize=8)
        ax.text(x[i]+w/2, realistic[i]+2, f'{realistic[i]:.1f}', ha='left', fontsize=8)
    fig.savefig(os.path.join(OUTDIR, 'fig_classify.pdf'))
    plt.close(fig)
    print('  fig_classify.pdf')


# ============================================================
# FIGURE 10: Timing Contention (Exp 5b) — Latency Distributions
# ============================================================
def fig_timing():
    rows = read_csv(os.path.join(RESULTS, 'artemisia-dlb-5b-nNJPL4', 'latency_summary.csv'))
    fig, ax = plt.subplots(figsize=(3.4, 2.2))

    cond_labels = {'baseline': 'Baseline (idle)', 'dlb': 'DLB flood', 'cpu': 'CPU-only (ctrl)'}
    conditions = []
    p50s = []
    p99s = []
    for r in rows:
        conditions.append(cond_labels.get(r['condition'], r['condition']))
        p50s.append(int(r['p50_ns']))
        p99s.append(int(r['p99_ns']))

    x = np.arange(len(conditions))
    ax.plot(x, p50s, 'o-', color=COLORS[0], label='p50', markersize=7, zorder=3)
    ax.plot(x, p99s, 's-', color=COLORS[1], label='p99', markersize=7, zorder=3)
    for i in range(len(x)):
        ax.annotate(str(p50s[i]), (x[i], p50s[i]), textcoords='offset points',
                    xytext=(-18, -12), fontsize=9, color=COLORS[0])
        ax.annotate(str(p99s[i]), (x[i], p99s[i]), textcoords='offset points',
                    xytext=(-18, 6), fontsize=9, color=COLORS[1])
    ax.set_xticks(x)
    ax.set_xticklabels(conditions, fontsize=9)
    ax.set_ylabel('Latency (ns)')
    ax.set_ylim(1350, 2000)
    ax.legend(fontsize=9, loc='upper right')
    ax.grid(True, alpha=0.3)
    fig.savefig(os.path.join(OUTDIR, 'fig_timing.pdf'))
    plt.close(fig)
    print('  fig_timing.pdf')


# ============================================================
# FIGURE 11: Performance p99 — Balanced
# ============================================================
def fig_perf_balanced():
    rows = read_csv(os.path.join(RESULTS, 'artemisia-dlb-lb-dRoULG', 'lb_summary.csv'))

    data = {}  # mode -> [(rate, p99)]
    for r in rows:
        if int(r['slow_mult']) != 1 or int(r['rate_keps']) == 0:
            continue
        mode = r['mode']
        rate = int(r['rate_keps'])
        p99 = float(r['p99_us'])
        data.setdefault(mode, []).append((rate, p99))

    fig, ax = plt.subplots(figsize=(3.4, 2.4))
    for mode, label, color, marker in [
        ('dlb', 'DLB', COLORS[0], 'o'),
        ('mutex', 'Mutex', COLORS[1], 's'),
        ('rr', 'Round-robin', COLORS[2], '^'),
    ]:
        pts = sorted(data.get(mode, []))
        if not pts:
            continue
        x, y = zip(*pts)
        ax.plot(x, y, marker=marker, color=color, label=label, markersize=6)

    ax.set_yscale('log')
    ax.set_xlabel('Offered Load (k events/s)')
    ax.set_ylabel('p99 Latency (μs)')
    ax.legend(fontsize=9)
    ax.grid(True, alpha=0.3, which='both')
    fig.savefig(os.path.join(OUTDIR, 'fig_perf_balanced.pdf'))
    plt.close(fig)
    print('  fig_perf_balanced.pdf')


# ============================================================
# FIGURE 12: Performance p99 — Imbalanced
# ============================================================
def fig_perf_imbalanced():
    rows = read_csv(os.path.join(RESULTS, 'artemisia-dlb-lb-dRoULG', 'lb_summary.csv'))

    data = {}
    for r in rows:
        if int(r['slow_mult']) != 4 or int(r['rate_keps']) == 0:
            continue
        mode = r['mode']
        rate = int(r['rate_keps'])
        p99 = float(r['p99_us'])
        data.setdefault(mode, []).append((rate, p99))

    fig, ax = plt.subplots(figsize=(3.4, 2.4))
    for mode, label, color, marker in [
        ('dlb', 'DLB', COLORS[0], 'o'),
        ('mutex', 'Mutex', COLORS[1], 's'),
        ('rr', 'Round-robin', COLORS[2], '^'),
    ]:
        pts = sorted(data.get(mode, []))
        if not pts:
            continue
        x, y = zip(*pts)
        ax.plot(x, y, marker=marker, color=color, label=label, markersize=6)

    ax.set_yscale('log')
    ax.set_xlabel('Offered Load (k events/s)')
    ax.set_ylabel('p99 Latency (μs)')
    ax.legend(fontsize=9)
    ax.grid(True, alpha=0.3, which='both')
    fig.savefig(os.path.join(OUTDIR, 'fig_perf_imbalanced.pdf'))
    plt.close(fig)
    print('  fig_perf_imbalanced.pdf')


if __name__ == '__main__':
    print('Generating figures...')
    fig_datapath()
    fig_exp4_sweep()
    fig_sn_reconfig()
    fig_patched_limit()
    fig_credits()
    fig_exp5a()
    fig_exp10_traces()
    fig_padded_vs_unpadded()
    fig_classify()
    fig_timing()
    fig_perf_balanced()
    fig_perf_imbalanced()
    print('Done. All figures in', OUTDIR)
