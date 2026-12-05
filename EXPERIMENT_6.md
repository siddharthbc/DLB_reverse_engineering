# Experiment 6: Input-Queue Ceiling

## Question

For each queue type (ordered, directed), how many events can sit in the input
queue before further enqueuing is refused?  Is the limit a hardware queue depth
or a software credit allocation?

## Setup

- **Host:** Artemisia (`artemisia.ece.ncsu.edu`), Intel DLB 2.0 PF at
  `0000:78:00.0`, kernel 6.17.8, driver/libdlb 8.14.0.
- **Procedure:** create one isolated scheduling domain with a single queue and
  a consumer port whose scheduling is disabled (events accumulate but are not
  drained).  Enqueue events one at a time until `dlb_send()` refuses.  At each
  step record the offered count, accepted count, the hardware waiting counter
  (`dlb_get_xstats` selector `0x10006` for LDB, `0x30003` for directed), and
  the reason for stopping.  Then enable the consumer and drain, validating every
  event ID in order.
- **Conditions:** 5 credit allocations (128, 256, 512, 1024, 2048) × 2 queue
  types (ordered, directed) = 10 conditions.
- **Trials:** 15 per condition × 2 blocks (reversed order in block 2) = 30
  trials per condition, 300 total.
- **Tools:** `queue_capacity.c`, `run_exp6.sh`.

## Results

Every trial produced identical results:

| Credits | Queue Type | Accepted | Waiting Counter | Drained | Stop Reason             |
|---------|-----------|----------|-----------------|---------|-------------------------|
| 128     | ordered   | 128      | 128             | 128     | software_credit_refusal |
| 128     | directed  | 128      | 128             | 128     | software_credit_refusal |
| 256     | ordered   | 256      | 256             | 256     | software_credit_refusal |
| 256     | directed  | 256      | 256             | 256     | software_credit_refusal |
| 512     | ordered   | 512      | 512             | 512     | software_credit_refusal |
| 512     | directed  | 512      | 512             | 512     | software_credit_refusal |
| 1024    | ordered   | 1024     | 1024            | 1024    | software_credit_refusal |
| 1024    | directed  | 1024     | 1024            | 1024    | software_credit_refusal |
| 2048    | ordered   | 2048     | 2048            | 2048    | software_credit_refusal |
| 2048    | directed  | 2048     | 2048            | 2048    | software_credit_refusal |

- **300/300 trials passed** with zero failures or alerts.
- Block order (forward vs reversed) made no difference.
- All events drained and validated (no missing, duplicate, or reordered IDs).
- Domain cleanup verified after every trial (32/32 scheduling domains free).

## Findings

1. **The input-queue ceiling equals the software credit allocation.**  The
   libdlb credit pool — not a fixed hardware buffer depth — is the binding
   constraint in every trial, up to the maximum tested (2048 of 8192 available
   LDB credits).
2. **The hardware waiting counter tracks accepted count with perfect fidelity.**
   No counter-width artifacts or saturation observed; the 14-bit LDB counter
   mask (0x3FFF = 16383) is well above the tested range.
3. **Ordered and directed queues behave identically** with respect to occupancy
   limits.  The queue type does not affect the ceiling.
4. **Security implication:** the queue ceiling per domain is a software-enforced
   credit partition.  An attacker outside the domain cannot fill a victim's
   queue because credits are domain-private.

## Data

- `smoke_results/exp6-full/exp6.csv` — per-trial CSV (300 rows).
- `smoke_results/exp6-full/run.log` — full run log with device state before/after.
