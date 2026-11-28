# Intel DLB Ordering and Reorder Capacity on Artemisia

The Intel DLB held later results behind the oldest unfinished event whenever we deliberately delayed that event in ordered mode. In the four-event sweep, adding about 50 µs to the oldest event delayed the first ordered result by about 50 µs. The first unordered result stayed near 11 µs. The next experiments measure how the DLB releases results when there are two gaps in the sequence and how many later results can accumulate behind one gap.

## Hardware and benchmark

Both DLB 2.0 devices were visible on Artemisia on November 18, 2026, with neither device bound to a kernel driver. On November 19, we built Intel driver 8.14.0 against the running kernel, loaded it for that boot, and bound PCI function 0000:78:00.0 to dlb2. The account could open /dev/dlb0, and both modes passed the four-event hardware smoke test. The second PCI function, 0000:f5:00.0, remained unbound after activation. [Initial hardware inventory](smoke_results/artemisia-hardware-20261118T164936Z.json) · [Setup commands and build logs](smoke_results/artemisia-dlb-8.14.0-setup.txt) · [Smoke test CSV](smoke_results/artemisia-dlb-8.14.0-smoke-cB2pN9/smoke.csv)

| Setting | Value for the measured runs |
|---|---|
| Host | artemisia.ece.ncsu.edu |
| Processor and placement | Intel Xeon Gold 5420+, logical CPU 2 on NUMA node 0 |
| Kernel | 6.17.8-1.el9.elrepo.x86_64 |
| DLB | Intel DLB 2.0, PCI 0000:78:00.0, /dev/dlb0 |
| Driver and SDK | Intel 8.14.0, with libdlb built under the account |
| Scope | One application using its own synthetic events, input queue, output queue, and scheduling domain |

The benchmark submits numbered events in order. It assigns one event to each worker port so the worker completions can be forwarded in a deliberately different order. It records when an event was sent, received by its worker, forwarded, and received by the downstream consumer. First-result time is the elapsed time from the start of a trial to the first downstream receive. It includes input setup, host API calls, and polling. [Benchmark source](order_bench.c) · [Build and run instructions](README.md#2-build-and-try-four-events)

## Completed experiment 1 — Reverse forwarding across batch sizes

We ran batches of 2, 4, and 8 events with 30 trials per mode and batch size. Each trial forwarded the events in reverse order and polled the downstream consumer during a 20 µs window before forwarding event 0. All 180 trials completed and all 840 event records passed validation. Every ordered trial delivered submission order and withheld all results until event 0 was forwarded. In every unordered trial, each of the other events arrived while event 0 was still held. The unordered delivery order was reverse submission order in these runs. [Summary CSV](smoke_results/artemisia-dlb-ordering-GmpX8L/summary.csv) · [Run log](smoke_results/artemisia-dlb-ordering-GmpX8L/run.log)

| Batch | Ordered, median first result (middle 50%) | Unordered, median first result (middle 50%) |
|---:|---:|---:|
| 2 | 25.89 µs (25.86–25.95) | 5.72 µs (5.68–5.77) |
| 4 | 31.29 µs (31.11–31.47) | 10.53 µs (10.46–10.62) |
| 8 | 41.40 µs (41.34–41.57) | 20.65 µs (20.57–20.87) |

The median gap was 20.17–20.76 µs across batch sizes. The median interval between forwarding the last later event and starting the forward of event 0 was about 20.1 µs. The first ordered result appeared roughly 0.7 µs after the event 0 forward call returned. The gap primarily reflects the deliberate wait for the oldest event. [Batch 2 raw CSV](smoke_results/artemisia-dlb-ordering-GmpX8L/batch-2.csv) · [Batch 4 raw CSV](smoke_results/artemisia-dlb-ordering-GmpX8L/batch-4.csv) · [Batch 8 raw CSV](smoke_results/artemisia-dlb-ordering-GmpX8L/batch-8.csv)

## Completed experiment 2 — No-wait control and hold-time sweep

We added forwarding-order and hold-time controls, then held the device, CPU, and batch size of four fixed. Each mode and condition ran twice in blocks of 15 trials. The second pass reversed both condition order and mode order. All 300 trials and 1,200 event records passed validation. [Exact commands and run log](smoke_results/artemisia-dlb-controls-F8NTVM/run.log)

| Forwarding order | Requested hold | Ordered median first result | Unordered median first result |
|---|---:|---:|---:|
| Submission | 0 µs | 10.64 µs | 10.78 µs |
| Reverse | 0 µs | 11.03 µs | 10.93 µs |
| Reverse | 5 µs | 16.19 µs | 10.63 µs |
| Reverse | 20 µs | 32.77 µs | 10.85 µs |
| Reverse | 50 µs | 61.33 µs | 10.69 µs |

With no imposed hold, the two modes had similar first-result times under this benchmark. In the reverse-forwarding sweep, ordered first-result latency rose by about one microsecond per additional microsecond of hold. Unordered latency stayed near 11 µs. In all 90 positive-hold trials per mode, the ordered consumer waited for event 0 and the unordered consumer received all three later events while event 0 was held. In the zero-hold conditions, the benchmark first polled the consumer after all four forwards. Early-result counts apply to the positive-hold conditions. Both modes delivered submission order in the submission-order control. With reverse forwarding, every ordered trial delivered 0–3 and every unordered trial delivered 3–0 in this workload. [Summary with measured holds and quartiles](smoke_results/artemisia-dlb-controls-F8NTVM/summary.csv) · [Raw event data](smoke_results/artemisia-dlb-controls-F8NTVM/events.csv)

![Ordered first-result latency increases with hold time while unordered latency stays near 11 microseconds](smoke_results/artemisia-dlb-controls-F8NTVM/first-result-vs-hold.png)

## Completed experiment 3 — Release behavior with two gaps

**Result.** Run on November 19, 2026. With events 0 and 4 held, forwarding event 0 released results 0–3 and nothing further; forwarding event 4 first, while event 0 stayed held, released nothing. After both were forwarded, every event arrived exactly once and the ordered output as a whole was 0–7. This supports release of a contiguous ready prefix up to the earliest open gap. Full data, counts, and commands are in [PLAN_REVIEW.md](PLAN_REVIEW.md). The design that was carried out follows.

**Question.** Can the ordered queue release a ready prefix while a second gap remains, or does the consumer observe the entire batch only after both gaps close?

1. Submit events 0–7 in order. Hold events 0 and 4 on separate worker ports and forward the other six events. Continue polling the consumer for a bounded observation window.
2. Forward event 0 while event 4 stays held. Continue polling for a second window and record which IDs arrive before event 4 is forwarded.
3. Forward event 4 and drain the output. Verify that every event arrives exactly once and that the ordered output as a whole is 0–7.
4. Run the same schedule in unordered mode. In ordered mode, also run the hold with the two missing events forwarded in the opposite order. This checks whether closing the later gap is enough to release any results while event 0 is still held.

| Observation | Interpretation |
|---|---|
| No ordered results with both gaps held, then 0–3 after forwarding 0, then 4–7 after forwarding 4 | Supports release of a contiguous ready prefix up to the next missing event. |
| No ordered results after forwarding 4 first while 0 stays held | Supports the earliest gap controlling release. |
| All six already-forwarded IDs can reach the unordered consumer while 0 and 4 are held | Confirms the later results were available in the control pipeline. |
| No prefix becomes visible after forwarding 0 | Check that the forward was accepted and repeat with a longer observation window before interpreting when release occurs. |
| Missing or duplicate IDs, or ordered output outside submission order | The trial failed validation. Check the forwarding schedule, event tracking, and queue configuration. |

Log which gaps were still open when each result arrived, and record the accepted forward time for events 0 and 4. A count of forwards alone cannot identify which gap closed.

## Completed experiment 4 — Effective reorder window size

**Result.** Run on November 19–20, 2026. With event 0 held and 64 sequence numbers configured, the device delivered 64 events (event 0 plus 63 later ones) and then stopped, however many were offered — delivered = min(offered, limit). The device's own scheduled-event counter sat at its limit of 64 while only event 0 was unforwarded, and forwarding event 0 restored progress every time. The plateau moved to 128 when the sequence-number group was reconfigured, and to 48, 32, or 16 when the scheduled-event limit was lowered below the sequence-number count with a patched private libdlb — so the stop is set by the scheduled-event limit itself, not by reorder storage. Full data, counters, and commands are in [PLAN_REVIEW.md](PLAN_REVIEW.md). The design that was carried out follows.

**Question.** How many later results can our ordered workload hold behind event 0, and where does the pipeline first stop making progress?

Both sequence-number groups on Artemisia were configured for 64 sequence numbers per ordered queue. Intel documents the allocation as a reorder resource and a limit on scheduled outstanding events. Our working hypothesis is that one unresolved oldest event can leave about 63 positions for later events. This test measures the application-visible limit in events under the selected configuration. Physical layout, entry width, and capacity in bytes remain separate questions. [Intel DLB 2.0 Programmer Guide, Ordered Sequence Numbers](https://cdrdv2-public.intel.com/613545/613545-dlb2-0-programmerguide-rev0-9.pdf#page=67)

1. Use a fixed number of ports in one scheduling domain. Hold event 0 on a dedicated worker port. A second worker port receives and forwards later events in receive order. The downstream consumer polls, drains, and releases results throughout the trial.
2. Sweep 32, 48, 63, 64, 65, 80, and 96 total events, including event 0. Run ordered mode with 0 held, unordered mode with 0 held, and ordered mode with 0 forwarded immediately. Start with 30 trials per condition. Keep CPU placement, port count, credit allocation, port history, and completion queue depth fixed during the initial sweep.
3. Track four counts throughout each trial. Count events accepted from the producer, delivered to workers, accepted for forwarding by the DLB, and received by the downstream consumer. Snapshot the counts just before forwarding a held event 0 and at a comparable elapsed time in the immediate-forward control. Track retries and use a bounded no-progress interval while work is pending. In the held cases, later forwards accepted minus later results observed at the consumer gives the observed pending backlog. Total worker receipts, including event 0, shows how many events the scheduler had delivered by that point.
4. Preserve enough forwarding capacity for event 0, then forward it when the observation window ends. Confirm progress resumes and validate every event after draining. Record the largest offered workload that made full progress and the first repeatable plateau. A trial that fails to drain or fails ID validation stays out of the capacity estimate.
5. Repeat near any plateau with a longer observation window, then with a different domain credit allocation. Change one setting at a time. If another sequence-number allocation becomes available on a dedicated device, repeat with that setting to see whether the threshold follows it.

| Observation | Interpretation |
|---|---|
| The producer continues accepting work, but the worker stops receiving near 63 later events only in ordered mode with 0 held. Forwarding 0 restores progress. | Supports the configured reorder window as the active scheduling limit. A threshold that moves with a second sequence-number allocation strengthens that inference. |
| Send or forward retries begin first, and the threshold moves with the domain credit allocation. | The application is hitting a credit limit before it can establish the reorder capacity. |
| A similar plateau appears in a control, or moves with port history or completion queue depth. | Investigate the shared harness, worker port, or consumer path. |
| A longer observation window allows more events to progress before forwarding 0. | The earlier plateau is likely limited by trial duration or throughput. |
| All later events forward at the largest offered workload while 0 stays held. | Report the number actually pending as a lower bound for this configuration. |

For the capacity result, plot the number accepted by each stage against the number of events offered while event 0 is held. Show the control curves and report progress after event 0 is forwarded. The gap between the counts identifies the stage to examine.

## Proposed experiment 5 — Domain isolation and sharing

*Experiments 3 and 4 have since been completed (see [PLAN_REVIEW.md](PLAN_REVIEW.md)). All three sub-experiments of experiment 5 below have been run, and a leakage demonstration built on the 5a channel, all written up in [PLAN_REVIEW.md](PLAN_REVIEW.md) Part 4: 5a found a working cross-domain read channel, 5b found no timing-contention slowdown (only a small power-state shift), 5c found partial protection of the device-wide setting, and the leakage step recovered a victim's workload class with 100% accuracy (chance for a blind observer and under a padding mitigation). The "96%" performance comparison is also done (PLAN_REVIEW.md Part 5): the DLB's benefit is lower tail latency at matched throughput, from lock avoidance and dynamic load balancing. The annotated component diagram is now done as well — see [datapath.png](datapath.png) and "The DLB datapath at a glance" in [PLAN_REVIEW.md](PLAN_REVIEW.md) — so the only remaining deliverable is restoring the machine at the end of the project. The design below is the plan of record; review the boundary-touching parts with the instructor.*

**Question.** A DLB scheduling domain is the interface's own unit of isolation. Does it actually isolate one application from another on our device, or can a second application in a separate domain observe or disturb the first?

Every run uses two of our own processes on one authorized host. **A** is a driver with known, programmed behavior, so we have ground truth. **B** is an observer with its own device handle and its own scheduling domain. Both are synthetic and under our control; a real integration (a DPDK or Envoy victim) is a later step, not part of this experiment. Ordered and unordered modes only. Atomic scheduling and the `LOCKID` flow table are revisited after this experiment, since their inflight storage and tables are separate device-global structures and may behave differently.

This experiment needs a new observer program for B and a launcher that starts A and B on separate physical cores with a common start, logs both processes' assigned IDs and A's ground-truth schedule, and restores any device-wide setting on exit. It is written so that [order_bench.c](order_bench.c) and [reorder_bench.c](reorder_bench.c), and their recorded checksums, stay unchanged.

### 5a — Cross-domain counter reads (confidentiality)

We already read our own queue counters through `dlb_get_xstats`, and on the PF the queue and port IDs are hardware IDs (measured). The driver source does not appear to check domain ownership on that call (inferred, from `dlb2_resource.c`; untested on the device). 5a tests that and, if it holds, measures it as a channel.

1. B creates its own domain with one queue it owns as a positive control, then sweeps the queue ID range, plus a few out-of-range values, calling the inflight-count, limit, and waiting selectors. Classify each response: an error, or a success with the limit and counts it reports. Record whether B can pick out A's queue without being told its ID, and separately repeat with the ID supplied.
2. A runs an ordered queue and parks a known number of events behind a held event 0, cycling through a known occupancy schedule over time. B polls the identified queue's inflight counter with timestamps.
3. Correlate B's series with A's schedule. Report whether the read reaches a foreign ID at all, the sample rate B can sustain, the smallest occupancy difference B can resolve, and any lag.

### 5b — Credit and arbiter contention (timing)

1. A and B run matched producer, queue, worker, and consumer pipelines in separate domains and on separate ports, each pinned to a separate physical core on the device's NUMA node.
2. Sweep A's offered load from idle to saturating, and measure B's enqueue-to-dequeue latency distribution at each level.
3. **Attribution control.** Repeat with A doing an equivalent amount of CPU and memory work but issuing no DLB traffic. Claim a DLB channel only if B's latency moves under A's DLB load and not under A's CPU-only load.
4. Vary whether A and B draw from separate credit allocations or from a device pool sized near exhaustion.

### 5c — A device-wide setting as a cross-application effect (integrity and availability)

We have shown that an unprivileged process can change a sequence-number group while it is idle (measured; see [PLAN_REVIEW.md](PLAN_REVIEW.md)). Untested: whether one application can disturb another through it.

1. While A holds an ordered queue on a sequence-number group, B alters that group's count or consumes its slots.
2. Record whether A's next ordered-queue creation fails or receives the changed value.
3. Restore the setting and confirm it on exit. Two of our own processes only.

### Reading the results

| Observation | Interpretation |
|---|---|
| B's counter read succeeds on a queue A owns and tracks A's programmed occupancy | A cross-domain read channel exists; the device does not isolate counter reads by domain. |
| B's read fails or returns nothing for IDs it does not own | Counter reads are isolated; 5a is not a channel on this device. |
| B's latency rises with A's DLB load but not with A's matched CPU-only load | A timing channel through shared credits or arbitration, attributable to DLB rather than general contention. |
| B's latency rises as much under A's CPU-only load | The effect is ordinary CPU or memory contention, not a DLB channel. |
| A's queue creation fails or changes after B alters the group | One application can degrade another through a device-wide setting. |
| Missing or duplicate IDs, or ordered output out of submission order, in A | The trial failed validation; fix the harness before interpreting. |

### Decision after experiment 5

If 5a or 5b shows a channel, the strongest one becomes the basis for a controlled leakage demonstration: a synthetic victim with a known secret, an observer limited to that channel, inference accuracy reported against a CPU-only baseline, and a test of which change (separate groups, separate credit pools, padding) removes the signal. If every part isolates, the result is that the scheduling domain is a real boundary, which is itself a finding worth reporting, and atomic mode is then the next place to look.
