# Experiment 10: Real-Application Victim — Cross-Domain Counter Probe

## Question

Does the cross-domain `inflight_count` channel (experiment 5a) still work
when the victim runs a realistic, time-varying DLB pipeline instead of the
synthetic park-and-hold workload used in earlier experiments?

## Background

Experiments 5a–9 used a **static** victim: `share_probe.c --role driver`
parked a fixed number of events in an ordered queue with consumers disabled.
The observer read a constant occupancy, and a leave-one-out classifier
achieved 100% accuracy on 4-class identification.

A real application does not hold events at a fixed level.  It has a
feedback-controlled pipeline with enqueues, dequeues, varying inter-arrival
rates, bursty traffic, and scheduling jitter.  If the counter read is too
noisy under realistic conditions, the channel is of theoretical interest
only.

This experiment replaces the static victim with a **feedback-controlled
flowing pipeline** (`realistic_victim.c`) that tracks a time-varying
occupancy target.  Four workload profiles create distinct signatures:

| Profile  | Pattern                                             |
|----------|-----------------------------------------------------|
| `web`    | Sinusoidal oscillation around 8 (low, smooth)       |
| `batch`  | Square wave 10 ↔ 45, 75 ms half-period (bursty)    |
| `stream` | Square wave 5 ↔ 30, 50 ms half-period (periodic)   |
| `ramp`   | Linear ramp from 5 to 50 over the run duration      |

The same 5a observer (`share_probe.c --role observer`) reads
`inflight_count` (selector 0x10000) cross-domain and the same LOO
nearest-centroid classifier attempts to identify the workload from the
occupancy trace.

## Setup

- **Host:** Artemisia, Intel DLB 2.0 (`dlb0`, PCI `0000:78:00.0`, NUMA 0).
- **Kernel:** 6.17.8-1.el9.elrepo.x86_64.
- **Tools:** `realistic_victim.c` (new), `share_probe.c` (5a observer,
  unchanged), `run_exp10.sh`, `classify_exp10.py`.
- **Victim parameters:** `cq_depth=128`, `history=128`, `credits=1024`,
  `seq_numbers=64`, `WORKERS=2`, `NFLOWS=8`, ordered input queue,
  `TAG=0xd1b1`, feedback loop tick 100 µs.
- **Observer parameters:** `sample_us=200`, `duration_ms=3500` (victim
  duration + 1500 ms), selector `0x10000` (`inflight_count`).
- **CPUs:** Victim on core 18, observer on core 22 (both NUMA node 0,
  selected by 3-second `/proc/stat` idle sampling).

**Conditions (3):**

| Condition | Observer target                              |
|-----------|----------------------------------------------|
| `leaky`   | Victim's actual queue ID (from info file)    |
| `blind`   | Unallocated queue ID 20 (attribution control)|
| `padded`  | Victim's queue, but victim pads to constant 55|

**Trials:** 30 per (profile, condition) = 4 × 3 × 30 = **360 trials**.
Two blocks of 15 with reversed condition order; trials shuffled within
each block (seeds 42 and 84).  Duration: 22 minutes, 0 failures.

## Results

### Classification Accuracy

| Condition | n   | Accuracy | 5a Baseline | Chance | Delta   |
|-----------|-----|----------|-------------|--------|---------|
| leaky     | 120 | **100.0%** | 100.0%    | 25.0%  | +0.0 pp |
| blind     | 120 | 25.0%    | 25.0%      | 25.0%  | +0.0 pp |
| padded    | 120 | 19.2%    | 26.2%      | 25.0%  | −7.0 pp |

### Confusion Matrices

**Leaky** (perfect classification — every profile correctly identified):

```
           web    batch  stream  ramp
web         30       0       0     0
batch        0      30       0     0
stream       0       0      30     0
ramp         0       0       0    30
```

**Blind** (all traces classified as `web` — the classifier has no signal):

```
           web    batch  stream  ramp
web         30       0       0     0
batch       30       0       0     0
stream      30       0       0     0
ramp        30       0       0     0
```

**Padded** (below chance — constant occupancy destroys all signal):

```
           web    batch  stream  ramp
web         14       8       1     7
batch       10       5       7     8
stream       8      10       2    10
ramp        12       8       8     2
```

## Findings

1. **The cross-domain counter channel works perfectly against a realistic
   victim.**  With a feedback-controlled flowing pipeline — continuous
   enqueues, dequeues, 2 workers, 8 flows, ordered scheduling, and
   time-varying occupancy — the observer still achieves 100.0% workload
   classification accuracy.  The channel is not degraded by pipeline
   dynamics, feedback-loop noise, or scheduling jitter.

2. **The result exactly matches the 5a static-victim baseline.**  Leaky
   accuracy is 100.0% (same as 5a), blind accuracy is 25.0% (same as 5a).
   The inflight counter tracks the victim's occupancy with the same
   fidelity whether the victim parks events at a constant level or runs
   a flowing pipeline with continuous traffic.

3. **Constant-occupancy padding remains an effective mitigation.**  Padded
   accuracy is 19.2%, below the 25% chance level and 7 pp below the 5a
   padded baseline of 26.2%.  The confusion matrix shows near-uniform
   misclassification.  The slight below-chance result is expected from
   LOO with small classes; the key finding is that the classifier extracts
   no usable signal from a constant-occupancy trace.

4. **The channel is practical, not just theoretical.**  Earlier experiments
   could have been dismissed as an artifact of unrealistic static
   occupancy.  This experiment shows the counter read is equally effective
   against traffic patterns representative of real workloads: web serving
   (smooth oscillation), batch processing (bursty square wave), stream
   processing (periodic switching), and linear ramp-up.

5. **Mitigation recommendation unchanged.**  Device-level isolation
   (SR-IOV VFs or separate PFs) blocks cross-device counter reads.  The
   scheduling domain is not a security boundary for counter reads under
   any tested workload pattern.

## Data

- `smoke_results/exp10-full/` — 360 observer traces
  (`exp10-{cond}-p{profile}-t{trial}.csv`).
- `smoke_results/exp10-full/exp10_classify.csv` — per-condition accuracy
  summary.
- `smoke_results/exp10-full/run.log` — full run log with hardware/software
  metadata and SHA-256 checksums.
- `realistic_victim.c` — feedback-controlled flowing pipeline victim.
- `run_exp10.sh` — orchestration script (360 trials, two blocks of 15).
- `classify_exp10.py` — LOO nearest-centroid classifier adapted for exp10.
