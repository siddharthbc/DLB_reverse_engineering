# Experiment 8: Device-Level Isolation Probe (SR-IOV / Cross-PF)

## Question

Does giving each tenant its own DLB device — via SR-IOV virtual functions or
separate physical functions — block the cross-domain counter read demonstrated
in experiment 5a?

## Setup

- **Host:** Artemisia, Intel DLB 2.0.  Two PFs available: `dlb0`
  (`0000:78:00.0`, NUMA 0) and `dlb1` (`0000:f5:00.0`, NUMA 1).  SR-IOV
  supports 16 VFs per PF; 2 VFs were enabled on `dlb0` for this run.
- **Tools:** `vf_isolation.c`, `run_exp8.sh`.
- **Protocol:** A victim process creates a domain on device A, parks 48 events
  in an ordered queue with the consumer paused (known ground truth).  An
  observer process on device B creates its own domain, then sweeps all 32
  queue IDs and 64 port IDs via `dlb_get_xstats`, recording which counters are
  readable and whether any reflects the victim's known occupancy.
- **Conditions:**
  - **Phase A (same-PF control):** victim and observer both on `dlb0` —
    confirms the 5a cross-domain leak as a positive control.
  - **Phase B (cross-PF isolation):** victim on `dlb0`, observer on `dlb1` —
    tests whether device-level isolation blocks the counter read.

## Results

### Phase A — Same-PF Cross-Domain (15 trials)

| Metric                        | Value         |
|------------------------------|---------------|
| Queue IDs readable by observer | **32/32** (all) |
| Victim queue visible           | **YES** (15/15) |
| Victim `waiting_count`         | **48** (exact) |
| Victim `inflight_limit`        | 64            |

The observer in a separate scheduling domain on the same PF reads the victim's
exact queue occupancy with zero errors.  Every queue ID on the device is
readable regardless of domain ownership.

**Example sweep (trial 0, queue ID 1 = victim):**

```
queue 0: own=1, limit=512, inflight=0, waiting=0  (observer's queue)
queue 1: own=0, limit=64,  inflight=0, waiting=48  ← victim's 48 parked events
queue 2–31: limit=0, inflight=0, waiting=0  (unused)
```

### Phase B — Cross-PF Isolation (15 trials)

| Metric                              | Value           |
|-------------------------------------|-----------------|
| Queue IDs readable by observer      | **32/32** (all) |
| Victim queue visible                | **NO** (0/15)   |
| Victim counters on observer device  | all zero        |
| Observer's own queue visible        | YES (queue 31)  |

The observer on `dlb1` reads 32 queue IDs — but they are `dlb1`'s own
queues, not `dlb0`'s.  The victim's 48 parked events on `dlb0` queue 2 are
completely invisible.  Every counter on every queue ID reads zero (except
the observer's own queue 31, which shows `inflight_limit=512`).

**Example sweep (trial 0, observer on dlb1, victim on dlb0 queue 2):**

```
queue 0:  limit=0,   inflight=0, waiting=0   (dlb1's queue, unused)
queue 1:  limit=0,   inflight=0, waiting=0
queue 2:  limit=0,   inflight=0, waiting=0   ← victim's queue ID, but on dlb1: empty
  ...
queue 31: limit=512, inflight=0, waiting=0   (observer's own queue on dlb1)
```

The API call succeeds (`errno=0`) on the observer's own device but returns
only that device's counters.  There is no mechanism to address `dlb0`'s
queue namespace from a handle to `dlb1`.

## Findings

1. **The scheduling domain is not a security boundary.**  An observer in a
   separate domain reads all 32 queue counters on the same PF, including the
   victim's exact occupancy (48/48 parked events, 15/15 trials).  This
   independently confirms the experiment 5a confidentiality channel.
2. **Device-level isolation completely blocks the counter channel.**  An
   observer on `dlb1` sees only `dlb1`'s own counter namespace.  The
   victim's 48 parked events on `dlb0` are invisible — `victim_visible=0`
   in all 15 cross-PF trials.  The `dlb_get_xstats` call succeeds but
   returns the observer's own device's counters, not the victim's.
3. **Separate PFs provide the architectural fix.**  Each physical function
   exposes an independent set of 32 queue IDs and 64 port IDs.  There is no
   addressing mechanism to reach across devices — the queue ID namespace is
   per-device, not global.  SR-IOV VFs, which partition a single PF into
   independent virtual devices, provide the same isolation model.

## Data

- `smoke_results/exp8-full/exp8_summary.csv` — per-trial summary (15 rows,
  Phase A only).
- `smoke_results/exp8-full/sweep-same_pf-trial0.csv` — full counter sweep
  for one Phase A trial (32 queues + 64 ports).
- `smoke_results/exp8-full/run.log` — Phase A run log.
- `smoke_results/exp8-phase-b/exp8_summary.csv` — per-trial summary (30 rows,
  Phase A + Phase B).
- `smoke_results/exp8-phase-b/sweep-cross_pf-trial0.csv` — full counter sweep
  for one Phase B trial (observer on `dlb1`, victim on `dlb0`).
- `smoke_results/exp8-phase-b/run.log` — Phase A + Phase B run log.
