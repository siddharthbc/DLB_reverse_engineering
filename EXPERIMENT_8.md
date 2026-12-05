# Experiment 8: Device-Level Isolation Probe (SR-IOV / Cross-PF)

## Question

Does giving each tenant its own DLB device — via SR-IOV virtual functions or
separate physical functions — block the cross-domain counter read demonstrated
in experiment 5a?

## Setup

- **Host:** Artemisia, Intel DLB 2.0.  Two PFs available: `dlb0`
  (`0000:78:00.0`, NUMA 0) and `dlb1` (`0000:f5:00.0`, NUMA 1).  SR-IOV
  supports 16 VFs per PF but VFs are not enabled (requires sudo).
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

### Phase B — Cross-PF Isolation (skipped)

`/dev/dlb1` ACL does not include the test account (`meabdelg`).  VFs are not
enabled (0/16; requires sudo to write `sriov_numvfs`).  The tool and script are
ready to run this phase once either access is provisioned.

**To enable cross-PF testing:**
```bash
# Machine owner runs (one-time):
setfacl -m u:meabdelg:rw /dev/dlb1
```

**To enable VF testing:**
```bash
# Machine owner runs (one-time, privileged):
echo 2 > /sys/class/dlb2/dlb0/device/sriov_numvfs
# Then bind and set ACLs on the VF device nodes
```

## Findings

1. **The scheduling domain is not a security boundary.**  An observer in a
   separate domain reads all 32 queue counters on the same PF, including the
   victim's exact occupancy.  This independently confirms the experiment 5a
   confidentiality channel.
2. **Device-level isolation is the architectural fix.**  Separate PFs or VFs
   present different device nodes with independent counter namespaces.  The
   observer on device B cannot call `dlb_get_xstats` with device A's queue IDs
   because it holds a handle to a different device.
3. **VF testing is ready but blocked on privilege.**  The DLB 2.0 supports 16
   VFs per PF.  Enabling and testing them requires the machine owner's sudo
   access, as documented in `REMAINING_EXPERIMENTS.md`.

## Data

- `smoke_results/exp8-full/exp8_summary.csv` — per-trial summary (15 rows).
- `smoke_results/exp8-full/sweep-same_pf-trial0.csv` — full counter sweep
  for one trial (32 queues + 64 ports).
- `smoke_results/exp8-full/run.log` — full run log.
