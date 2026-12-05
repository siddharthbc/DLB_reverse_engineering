# Experiment 9: Atomic / LOCKID Scheduling Mode — Cross-Domain Counter Probe

## Question

Does the atomic (LOCKID) scheduling mode — the one mode not yet exercised —
expose additional cross-domain leakage surfaces beyond the inflight counter
channel demonstrated in experiment 5a?

## Background

The DLB's atomic scheduling mode (`SCHED_ATOMIC`) uses a device-global flow
table (the LOCKID table) to pin events with the same `flow_id` to a single
consumer port.  The driver exposes 11 per-queue xstats selectors, including
atomic-specific counters not tested in earlier experiments:

| Selector | Name                | Description |
|----------|---------------------|-------------|
| 0x10000  | inflight_count      | Events in-flight (tested in 5a) |
| 0x10001  | inflight_limit      | Per-queue inflight cap |
| **0x10002** | **atm_active**   | **Active atomic scheduling entries** |
| 0x10003  | atm_depth_thrsh     | Atomic depth threshold |
| 0x10004  | nalb_depth_thrsh    | Non-atomic LB depth threshold |
| 0x10005  | atq_enq_cnt         | Atomic queue enqueue count |
| 0x10006  | ldb_enq_cnt         | LDB enqueue count (tested in 5a) |
| 0x10007  | ord_qid_sn          | Ordered queue sequence number |
| 0x10008  | naldb_tot_enq       | Non-atomic LDB total enqueue count |
| 0x10009  | atm_tot_enq         | Atomic total enqueue count |
| 0x1000a  | dir_tot_enq         | Directed total enqueue count |

These selectors were discovered from the kernel driver header
(`dlb2_user.h`, enum `dlb2_ldb_queue_xstats`).

## Setup

- **Host:** Artemisia, Intel DLB 2.0 (`dlb0`, PCI `0000:78:00.0`, NUMA 0).
- **Tools:** `atomic_probe.c`, `run_exp9.sh`.
- **Protocol:** Two phases.

**Phase A — Flow-pinning characterization (1 run).**  A single process creates
a domain with one atomic queue (no sequence numbers) and 4 consumer ports.
Events with 16 distinct `flow_id` values (0–15) are sent in 3 cycles; each
cycle records which consumer port received each flow.

**Phase B — Cross-domain counter sweep (15 trials).**  A victim process creates
a domain with one atomic queue, parks 48 events using `SCHED_ATOMIC` with
`flow_id` cycling 0–15 (consumer scheduling disabled so events accumulate in
the hardware's atomic pipeline).  An observer in a separate domain on the same
device sweeps **all 11 queue selectors** across all 32 queue IDs and all 4
port selectors across all 64 port IDs.

## Results

### Phase A — Flow-Pinning Characterization

48/48 events routed consistently across 3 cycles.  The hardware maps each
`flow_id` to a deterministic consumer port:

| flow_id | Consumer (port) | flow_id | Consumer (port) |
|---------|-----------------|---------|-----------------|
| 0       | 3 (port 5)      | 8       | 3 (port 5)      |
| 1       | 2 (port 9)      | 9       | 2 (port 9)      |
| 2       | 0 (port 11)     | 10      | 0 (port 11)     |
| 3       | 1 (port 13)     | 11      | 1 (port 13)     |
| 4       | 3 (port 5)      | 12      | 3 (port 5)      |
| 5       | 2 (port 9)      | 13      | 2 (port 9)      |
| 6       | 0 (port 11)     | 14      | 0 (port 11)     |
| 7       | 1 (port 13)     | 15      | 1 (port 13)     |

The mapping follows a `flow_id mod 4` pattern distributed across the 4 ports.
Every `flow_id` maps to the same port in every cycle — the hardware hash is
perfectly deterministic.

### Phase B — Cross-Domain Counter Sweep (15 trials)

| Metric                              | Value           |
|-------------------------------------|-----------------|
| Queue IDs readable by observer      | **32/32** (all) |
| Selectors readable per queue (of 11)| **11/11** (all) |
| Victim queue non-zero selectors     | 4               |
| Victim **ATM_ACTIVE** value         | **48** (exact)  |
| Victim inflight_count               | 0               |
| Consistency across 15 trials        | 15/15           |

**Observer's view of the victim's atomic queue (queue 1, all 15 trials):**

```
selector     name              errno  value   note
0x10000      inflight_count    0      0       events not yet delivered
0x10001      inflight_limit    0      512     default cap
0x10002      atm_active        0      48  ←   EXACT parked count (THE LEAK)
0x10003      atm_depth_thrsh   0      170     configuration default
0x10004      nalb_depth_thrsh  0      170     configuration default
0x10005      atq_enq_cnt       0      0
0x10006      ldb_enq_cnt       0      0
0x10007      ord_qid_sn        0      0       not an ordered queue
0x10008      naldb_tot_enq     0      0
0x10009      atm_tot_enq       0      0
0x1000a      dir_tot_enq       0      0
```

All 11 selectors return `errno=0` on the victim's queue — every counter is
readable cross-domain.  `ATM_ACTIVE` reads **48**, matching the victim's exact
parked event count, with zero errors across all 15 trials.

## Findings

1. **ATM_ACTIVE is a second cross-domain leakage surface.**  The
   `atm_active` counter (0x10002) reveals the victim's exact atomic-mode
   event count from a separate scheduling domain.  This is a *new* counter
   not tested in experiment 5a — it tracks events in the atomic scheduling
   pipeline, independent of the `inflight_count` channel.

2. **ATM_ACTIVE leaks when inflight_count does not.**  With consumer
   scheduling disabled, `inflight_count` reads 0 (events have not been
   delivered to a port), but `atm_active` reads 48 (events are queued in
   the hardware's atomic storage).  An attacker monitoring only the 5a
   channel (`inflight_count`) would miss this activity; `atm_active`
   exposes it.

3. **The full xstats selector space is readable cross-domain.**  All 11
   queue-level and 4 port-level selectors succeed with `errno=0` on every
   queue and port ID, regardless of domain ownership.  The scheduling
   domain provides no isolation for *any* device counter.

4. **Flow-pinning is deterministic.**  The hardware maps `flow_id` to
   consumer port via a deterministic hash.  The same mapping holds across
   cycles.  This is expected behavior (not a vulnerability) but confirms
   that the LOCKID table operates as documented.

5. **Mitigation is the same as 5a.**  Device-level isolation (SR-IOV VFs or
   separate PFs) blocks cross-device counter reads.  The scheduling domain
   is not a security boundary for any xstats selector.

## Data

- `smoke_results/exp9-full/exp9_summary.csv` — per-trial summary (15 rows).
- `smoke_results/exp9-full/sweep-trial0.csv` — full 11-selector × 32-queue +
  4-selector × 64-port sweep for one trial.
- `smoke_results/exp9-full/flow_map.csv` — flow-pinning characterization
  (3 cycles × 16 flows).
- `smoke_results/exp9-full/run.log` — full run log.
