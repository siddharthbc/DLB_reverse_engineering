# Experiment 7: Resource Pool Enumeration and Shared-Pool Exhaustion

## Question

What are the DLB 2.0 device resource totals, which resources are private to a
scheduling domain vs shared device-wide, and can one process exhaust a shared
pool to deny service to another (the **availability** leg of C-I-A)?

## Setup

- **Host:** Artemisia, Intel DLB 2.0 PF at `0000:78:00.0`, kernel 6.17.8,
  driver/libdlb 8.14.0.
- **Tools:** `resource_exhaust.c`, `run_exp7.sh`.

### Phase 1 — Enumerate

Create scheduling domains (each requesting 1 LDB queue, 1 LDB port, 16 LDB
credits, 16 directed credits) in a loop until allocation fails.  Record the
count at failure and the remaining resources at each step.

### Phase 2 — Resource Map

Read `sysfs` total and available resource counts.  Classify each resource type
as domain-private (allocated at domain creation, returned on reset) or
device-global/shared.

### Phase 3 — Availability Attack

**Process A** creates scheduling domains that consume all sequence-number (SN)
group 0 slots.  While A holds them, a forked **process B** tries to create a
domain with an ordered queue on SN group 0.  Repeat with both SN groups
exhausted.  15 trials per condition, 30 total.

## Results

### Phase 1 — Device Totals

| Resource                | Total  | Per Minimal Domain |
|------------------------|--------|--------------------|
| Scheduling domains      | 32     | 1                  |
| LDB queues              | 32     | 1                  |
| LDB ports               | 64     | 1                  |
| Directed ports           | 64     | 0                  |
| LDB credits             | 8192   | 16                 |
| Directed credits         | 4096   | 16                 |
| History-list entries     | 2048   | —                  |
| Atomic inflights         | 2048   | —                  |
| SN group 0 slots         | 16     | —                  |
| SN group 1 slots         | 16     | —                  |
| SN group 0 SNs/queue     | 64     | (device-wide setting) |
| SN group 1 SNs/queue     | 64     | (device-wide setting) |

All 32 domains can be created simultaneously.  Domain creation fails at index
32 with `DLB2_ST_DOMAIN_UNAVAILABLE`.

### Phase 2 — Private vs Shared

| Classification       | Resources |
|---------------------|-----------|
| **Domain-private**   | Queues, ports, credits, history-list entries, SN slots (allocated at domain creation, returned on reset) |
| **Device-global / shared** | SN group SNs-per-queue setting (writable via sysfs, shared across all domains), counter/xstats interface (readable cross-domain, demonstrated in experiment 5a) |

### Phase 3 — Availability Attack

**Exhaust SN group 0 only:** Process A grabs all 16 SN0 slots (2 domains × 8
slots each).  Process B tries to create an ordered queue:

> `B_result: denied_ordered_queue, sn_requested=64, errno=22 (Invalid argument)`

**Result: B is denied in 15/15 trials.**

**Exhaust both SN groups:** Same result — B denied in 15/15 trials.

All resources restored after every trial (32/32 domains, 16/16 SN slots both
groups).

## Findings

1. **Shared-pool exhaustion is a confirmed availability attack.**  One
   unprivileged process can deny ordered-queue service to all other processes by
   consuming the device-global SN slot pool.  This requires only 2 scheduling
   domains (16 slots at 8 per domain) — a small fraction of the 32 available.
2. **The attack requires no privilege.**  Any user with `/dev/dlb0` read-write
   access can exhaust SN slots.  The driver does not enforce per-user quotas.
3. **This is the "A" in C-I-A** for the DLB.  Combined with the confidentiality
   channel (experiment 5a) and the integrity finding (experiment 5c), the DLB
   has vulnerabilities in all three security properties.
4. **Mitigation:** partition SN group resources at provisioning time (e.g. via
   SR-IOV VFs that each receive a fixed SN slot allocation), or enforce per-user
   resource quotas in the driver.

## Data

- `smoke_results/exp7-full/exhaust.csv` — per-trial exhaustion results (30 rows).
- `smoke_results/exp7-full/enumerate.txt` — full enumeration output.
- `smoke_results/exp7-full/resource_map.txt` — sysfs resource classification.
- `smoke_results/exp7-full/run.log` — full run log.
