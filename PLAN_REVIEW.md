# Plan review and results for DLB experiments 3 and 4

On November 19, 2026 we checked the plan in [EXPERIMENTS.md](EXPERIMENTS.md) against the raw data and Intel's 8.14.0 source, made five changes to experiment 4, and then ran experiments 3 and 4 on Artemisia. On November 20 we ran the two follow-up tests that were still open. Every condition gave the same counts in every trial.

- **Experiment 3.** An ordered queue released the ready results up to the next missing event. With events 0 and 4 held, forwarding event 0 released results 0–3 and nothing else. Forwarding event 4 first released nothing.
- **Experiment 4.** With event 0 held, the device delivered 64 events to workers (event 0 plus 63 later ones) and then stopped, however many were offered. The queue was configured with 64 sequence numbers. Forwarding event 0 restored progress every time.
- **Why it stops.** The device's own count of scheduled events for the queue read 64, its limit, even though only event 0 was still unforwarded. A forwarded event kept counting until the older event was forwarded.
- **What sets the 64.** The stop follows the queue's limit on scheduled events. With 128 sequence numbers it moved to 128, and it returned to 64 when the setting was restored. With 64 sequence numbers and the limit lowered to 48, 32 or 16, it stopped at 48, 32 or 16.
- **Still open.** Every run used a single application. What one application can see or change for another has not been tested.

This document records the review, the changes, and the results. [EXPERIMENTS.md](EXPERIMENTS.md) now marks experiments 3 and 4 as completed and leads each with its result; [README.md](README.md) still describes them as proposed.

## The DLB datapath at a glance

![Annotated Intel DLB 2.0 datapath: the boxes are the documented pipeline and the numbered pins mark what each experiment established.](datapath.png)

The figure maps every finding to the stage it probes: experiments 1–4 to the reorder and sequence-number logic (pins 1 and 2), experiment 5a and the leakage demonstration to the device-counter read that crosses the scheduling-domain boundary (pin 3), experiment 5b to that boundary's timing isolation (pin 4), and the performance comparison to the dispatch path (pin 5). The boxes come from the DLB 2.0 patent, the [Programmer Guide](https://cdrdv2-public.intel.com/613545/613545-dlb2-0-programmerguide-rev0-9.pdf), and the 8.14.0 driver source; the pins come from our own measurements. The figure is drawn by [plot_datapath.py](plot_datapath.py).

## Part 1. Review of the plan

### What we confirmed

Every number reported for experiments 1 and 2 reproduces from the raw CSV files.

| Claim in EXPERIMENTS.md | Recomputed from raw data |
|---|---|
| Experiment 1: 180 trials, 840 event records | 180 and 840 |
| Experiment 1: first-result medians and middle 50% for batches of 2, 4 and 8 | Identical to three decimals |
| Experiment 1: ordered minus unordered gap of 20.17–20.76 µs | 20.17, 20.76 and 20.75 µs |
| Experiment 1: 20.1 µs hold, first ordered result about 0.7 µs after the forward | 20.08–20.11 µs and 0.71–0.74 µs |
| Experiment 2: 300 trials, 1,200 event records, ten table medians | Identical |
| Experiment 2: about one microsecond of delay per microsecond of hold | Least-squares slope of 1.006 |
| Experiments 1 and 2: delivery orders and early-result counts | Identical |

We also confirmed the following.

- The local [order_bench.c](order_bench.c) and the driver archive match the checksums in the run and setup logs.
- Page 67 of Intel's Programmer Guide says what the plan cites: the sequence-number count sets the queue's reorder storage and also caps its scheduled outstanding events. [Intel DLB 2.0 Programmer Guide](https://cdrdv2-public.intel.com/613545/613545-dlb2-0-programmerguide-rev0-9.pdf#page=67)
- The hardware inventory, the other-host results, the benchmark defaults, and the CSV column descriptions in the README are accurate.

### Changes made to experiment 4 before running it

Each change follows from Intel's 8.14.0 driver and library source, which is in `dlb_linux_src_release_8.14.0.txz` at the project root. File paths below are inside that archive.

| # | What the plan said | What the source shows | What we did |
|---|---|---|---|
| 1 | Hold event 0 on a dedicated worker port. | A port that stays enabled can have up to eight later events parked in its consumer queue. The second worker would then stop near 55, not 63. | The benchmark disables scheduling on the holding port as soon as it has event 0. |
| 2 | Try another sequence-number setting if one becomes available. | It is available now. The driver accepts 128, 256, 512 or 1024 for a group with no slots in use (`driver/dlb2/base/dlb2_resource.c`, line 7266). No privilege is needed beyond access to `/dev/dlb0`. | Kept out of the main sweep because the setting is device-wide. Run on November 20 as a separate step that restores the setting. See [Part 3](#part-3-runs-on-november-20-2026). |
| 3 | A stop near 63 later events supports the reorder window as the limit. | The guide says a released event no longer counts against the limit. Read literally, that predicts no stop here, because only event 0 is unreleased. libdlb also sets the queue's scheduled-event limit equal to its sequence-number count (`libdlb/dlb2_ioctl.c`, lines 132–133), so the two cannot be separated by configuration. | We read the device's own counters at the moment progress stopped. This shows which count is at its limit. On November 20 we also set the limit below the sequence-number count, using a patched private copy of libdlb. |
| 4 | Count events "accepted by the DLB". | `dlb_send` and `dlb_forward` only check libdlb's software credit pool. The enqueue is a write with no hardware status (`libdlb/dlb.c`, line 2785). | The counters are labelled as accepted by libdlb. A hardware drop would raise a domain alert or leave an ID missing. Both fail the trial. |
| 5 | Keep enough forwarding capacity for event 0. | Ports take credits in batches of 32, and disabling scheduling on a port returns its cached credits to the pool (`libdlb/dlb.c`, line 2121). Event 0's forward therefore needs a credit from the pool at release time. | The benchmark refuses to run unless the domain has at least the offered events plus 96 credits. |

### Smaller points

- **Both sequence-number groups.** The plan says both groups were set to 64, but the earlier logs recorded only the group in use. Every new run log now records both values from sysfs. Both read 64 before and after each run.
- **The 20 µs row in experiment 2.** The reported 32.77 µs pools two blocks whose medians differ by 1.8 µs (32.93 and 31.15 µs). The other rows agree within 0.5 µs. The slope claim still holds.
- **Stale comment.** Comments and usage text in `order_bench.c` say "libdlb 8.9 API", though all runs used 8.14.0.
- **Scope.** The plan covers the existence and capacity of the reorder mechanism. The sharing, value-dependence, performance-claim and leakage steps in the course brief are not planned yet.

## Part 2. Runs on November 19, 2026

### Setup

We wrote a separate program, [reorder_bench.c](reorder_bench.c), so that `order_bench.c` and its recorded checksum stay as they were for experiments 1 and 2. The domain layout, credit rule, queue depth and event format are the same as before.

| Setting | Value |
|---|---|
| Host, kernel, driver, device | Same as experiments 1 and 2: Artemisia, 6.17.8-1.el9.elrepo.x86_64, Intel 8.14.0, `/dev/dlb0` at PCI 0000:78:00.0 |
| CPU | Logical CPU 16 on NUMA node 0, the device's node. Its sibling is CPU 72. |
| Why not CPU 2 | Another user's job was running on CPUs 2–7. CPU 16 and its sibling were idle (0–3% busy) before and after every run. |
| Sequence numbers per queue | 64 in both groups; the ordered queue used group 0 |
| Per-port settings | Consumer queue depth 8 and 16 history entries, unless a check says otherwise |
| Trials | 30 per condition, as two blocks of 15 with the condition order reversed in the second block |

All 1,350 trials completed and all 76,800 event records passed validation. Every ordered trial delivered submission order. No send or forward was ever retried.

Timings below are medians with the middle 50% in parentheses. They include host calls and polling, and they were taken on CPU 16, so compare them with experiments 1 and 2 only loosely.

### Experiment 3. Release behavior with two gaps

Eight events were submitted in order, one per worker port. Events 0 and 4 were held and the other six were forwarded. We then forwarded one held event, watched the consumer for 20 µs, forwarded the other, and drained.

| Queue | Forwarded first | While both were held | After the first forward | After the second forward | Device's scheduled-event count after each step |
|---|---|---|---|---|---|
| Ordered | Event 0 | No results | 0, 1, 2, 3 | 4, 5, 6, 7 | 8, then 4, then 0 |
| Ordered | Event 4 | No results | No results | 0–7 in order | 8, then 8, then 0 |
| Unordered | Event 0 | 1, 2, 3, 5, 6, 7 | 0 | 4 | 2, then 1, then 0 |
| Unordered | Event 4 | 1, 2, 3, 5, 6, 7 | 4 | 0 | 2, then 1, then 0 |

All 30 trials of each condition showed the pattern in its row. A second run with 200 µs windows gave the same table. [Summary](smoke_results/artemisia-dlb-gaps-M7xhtM/summary.csv) · [Raw events](smoke_results/artemisia-dlb-gaps-M7xhtM/events.csv) · [Run log](smoke_results/artemisia-dlb-gaps-M7xhtM/run.log) · [200 µs run](smoke_results/artemisia-dlb-gaps-200us-J5yJgs/summary.csv)

- **Prefix release.** After event 0 was forwarded, the first result reached the consumer 0.73 µs (0.72–0.74) later and the fourth 1.20 µs (1.19–1.21) later, never more than 2.6 µs. Results 5–7 stayed back until event 4 was forwarded.
- **The earliest gap controls release.** Forwarding event 4 while event 0 was held released nothing. After event 0 was then forwarded, the eighth result arrived 2.01 µs (1.99–2.04) later, never more than 3.5 µs.
- **The results were available.** In unordered mode all six forwarded events reached the consumer while events 0 and 4 were held.
- **The device keeps counting forwarded events.** In ordered mode the device counted eight scheduled events with only two unforwarded. In unordered mode it counted two.

### Experiment 4. Effective reorder window

Event 0 went to a worker port that held it. A second worker port received every later event and forwarded it at once. The trial ran until no stage advanced for 200 µs. We then recorded the counts, forwarded event 0, and drained.

The table shows the ordered queue with event 0 held. Every one of the 30 trials in a row gave the same counts.

| Events offered | Accepted from the producer | Delivered to workers | Forwards accepted | Received by the consumer | Device: scheduled-event count | Device: still waiting in the queue |
|---:|---:|---:|---:|---:|---:|---:|
| 32 | 32 | 32 | 31 | 0 | 32 | 0 |
| 48 | 48 | 48 | 47 | 0 | 48 | 0 |
| 63 | 63 | 63 | 62 | 0 | 63 | 0 |
| 64 | 64 | 64 | 63 | 0 | 64 | 0 |
| 65 | 65 | 64 | 63 | 0 | 64 | 1 |
| 80 | 80 | 64 | 63 | 0 | 64 | 16 |
| 96 | 96 | 64 | 63 | 0 | 64 | 32 |

![With event 0 held, an ordered queue stops at 64 delivered events while both controls deliver every offered event](smoke_results/artemisia-dlb-window-G1JnFH/stage-counts-vs-offered.png)

The two control lines in the right panel differ by one event, which is the held event 0 itself. [Summary](smoke_results/artemisia-dlb-window-G1JnFH/summary.csv) · [Per-trial data](smoke_results/artemisia-dlb-window-G1JnFH/trials.csv) · [Raw events](smoke_results/artemisia-dlb-window-G1JnFH/events.csv) · [Run log](smoke_results/artemisia-dlb-window-G1JnFH/run.log)

- **The stop is at the worker stage.** The producer's sends were all accepted. Workers received 64 events and no more. The device reported the remainder still waiting in the input queue.
- **Both controls ran through.** With an unordered queue and event 0 held, every offered event was delivered and every later result reached the consumer. The same happened with an ordered queue when event 0 was forwarded at once.
- **The scheduled-event count was at its limit.** The device reported 64 scheduled events for the queue, equal to its limit of 64. Its per-port counts were 1 on the holding port and 0 on the forwarding port. So 63 events that the worker had already forwarded still counted against the queue.
- **Progress resumed on release.** After event 0 was forwarded, the first result arrived a median of 0.82 µs later, and never more than 2.2 µs. Everything drained in submission order, in 15 µs for 64 events and 25 µs for 96.
- **The stop was not a matter of time.** Progress stopped 23–27 µs into the trial and the counts were taken at 213–241 µs. The controls had finished all 96 events within 69 µs.

#### Checks near the limit

Each check changed one setting from the main sweep and repeated the ordered queue with event 0 held, 30 trials per size.

| Setting changed | Delivered at 63, 64, 65 and 96 offered | Retries |
|---|---|---:|
| None (main sweep: 200 µs, 256 credits, queue depth 8) | 63, 64, 64, 64 | 0 |
| No-progress interval of 2,000 µs | 63, 64, 64, 64 | 0 |
| No-progress interval of 20,000 µs | 63, 64, 64, 64 | 0 |
| 512 credits for the domain | 63, 64, 64, 64 | 0 |
| Consumer queue depth 16 with 32 history entries | 63, 64, 64, 64 | 0 |

[Summary](smoke_results/artemisia-dlb-window-checks-4IcxHd/summary.csv) · [Per-trial data](smoke_results/artemisia-dlb-window-checks-4IcxHd/trials.csv) · [Run log](smoke_results/artemisia-dlb-window-checks-4IcxHd/run.log)

## Part 3. Runs on November 20, 2026

Two follow-up runs asked what sets the stop at 64. Both repeated the held-event sweep from experiment 4 with the same benchmark binary: an ordered queue, event 0 held, and 30 trials per row as two blocks of 15 with the order reversed in the second block.

All 2,400 trials completed and all 157,440 event records passed validation. No send or forward was retried, and every trial drained in submission order after event 0 was forwarded. In every trial, the number of events delivered to workers was the smaller of the number offered and the queue's scheduled-event limit. Of these trials, 1,290 offered more than the limit.

### Setup

| Setting | Value |
|---|---|
| Host, kernel, driver, device, benchmark | Same as Part 2. The benchmark binary's checksum matches the November 19 logs. |
| CPU | Logical CPU 18 (sibling 74) for the sequence-number run and CPU 22 (sibling 78) for the limit run, both on NUMA node 0 |
| Why not CPU 16 | It was about 50% busy on November 20. Each run used the quietest of five candidate cores, sampled for three seconds just before it started. |
| Other use of the device | None. All 32 scheduling domains and every sequence-number slot were free before and after both runs. |

### Changing the sequence-number setting

[run_reorder_sn.sh](run_reorder_sn.sh) ran the same sweep four times with identical commands. Between the phases it changed group 1 of `/dev/dlb0` from 64 to 128 sequence numbers per queue and back. Group 1 held the changed value for a few seconds, and the whole run took ten.

| Phase | Queue's group and its setting | Limit the device reported | Delivered to workers at 63, 64, 65, 127, 128, 129 and 160 offered |
|---|---|---:|---|
| 1. Before the change | Group 1 at 64 | 64 | 63, 64, 64, 64, 64, 64, 64 |
| 2. Group 1 set to 128 | Group 1 at 128 | 128 | 63, 64, 65, 127, 128, 128, 128 |
| 3. The other group, while group 1 was at 128 | Group 0 at 64 | 64 | 63, 64, 64, 64, 64, 64, 64 |
| 4. Group 1 restored to 64 | Group 1 at 64 | 64 | 63, 64, 64, 64, 64, 64, 64 |

Each row is 210 trials, 30 per size. [Run log](smoke_results/artemisia-dlb-sn-mLxJrR/run.log) · Summaries: [before](smoke_results/artemisia-dlb-sn-mLxJrR/1-before/summary.csv) · [changed](smoke_results/artemisia-dlb-sn-mLxJrR/2-changed/summary.csv) · [other group](smoke_results/artemisia-dlb-sn-mLxJrR/3-other-group/summary.csv) · [restored](smoke_results/artemisia-dlb-sn-mLxJrR/4-restored/summary.csv)

- **The stop follows the setting.** It moved from 64 to 128 and back to 64 on the same group, with nothing else changed.
- **The count was again at its limit.** With 128 sequence numbers and 160 events offered, the device counted 128 scheduled events and 32 still waiting. Only event 0 was unforwarded.
- **The setting is per group.** A queue on group 0 still stopped at 64 while group 1 was at 128.
- **The change needs no privilege.** The ordinary course account made it through a libdlb call. The driver allows it whenever no queue is using the group. At 128, group 1 offers 8 queue slots instead of 16.
- **The script protects the setting.** It refuses to start if any scheduling domain exists on the device, and it restores group 1 on every exit path. Sysfs showed both groups at 64 before and after the run.

### Lowering the scheduled-event limit below the sequence-number count

Intel's libdlb always sets an ordered queue's scheduled-event limit equal to its sequence-number count, so stock software cannot tell the two apart. [libdlb-qid-inflight-limit.patch](libdlb-qid-inflight-limit.patch) adds 14 lines to a private copy of libdlb so that the limit can be read from an environment variable. [run_reorder_limit.sh](run_reorder_limit.sh) builds that copy inside its run directory and uses it for every run in this set. The installed library and the device settings were not touched, and the queue kept 64 sequence numbers throughout.

| Limit requested | Limit the device reported | Delivered at 15, 16, 17 offered | At 31, 32, 33 | At 47, 48, 49 | At 63, 64, 65 | At 96 |
|---|---:|---|---|---|---|---:|
| Not set (library default) | 64 | 15, 16, 17 | 31, 32, 33 | 47, 48, 49 | 63, 64, 64 | 64 |
| 48 | 48 | 15, 16, 17 | 31, 32, 33 | 47, 48, 48 | 48, 48, 48 | 48 |
| 32 | 32 | 15, 16, 17 | 31, 32, 32 | 32, 32, 32 | 32, 32, 32 | 32 |
| 16 | 16 | 15, 16, 16 | 16, 16, 16 | 16, 16, 16 | 16, 16, 16 | 16 |

Each row is 390 trials, 30 per size. [Run log](smoke_results/artemisia-dlb-limit-lJIX09/run.log) · [Library build log](smoke_results/artemisia-dlb-limit-lJIX09/library-build.log) · Summaries: [default](smoke_results/artemisia-dlb-limit-lJIX09/limit-unset/summary.csv) · [48](smoke_results/artemisia-dlb-limit-lJIX09/limit-48/summary.csv) · [32](smoke_results/artemisia-dlb-limit-lJIX09/limit-32/summary.csv) · [16](smoke_results/artemisia-dlb-limit-lJIX09/limit-16/summary.csv)

- **The stop follows the limit, not the sequence-number count.** With 64 sequence numbers and a limit of 16, workers received 16 events (event 0 plus 15 later ones) and then nothing until event 0 was forwarded.
- **The patched library behaves like the stock one when the variable is unset.** That row matches experiment 4.
- **This explains the 64.** The stop seen in experiment 4 is the scheduled-event limit. The sequence-number count matters because libdlb copies it into the limit, and because the driver rejects a limit above it.
- **Release timing was unchanged.** After event 0 was forwarded, the first result arrived a median of 0.83 µs later in both runs. Six of the 2,400 trials took longer than 2 µs, and the slowest took 16.6 µs.

## Part 4. Experiment 5 — domain isolation and sharing (started November 20, 2026)

This is the first part of [experiment 5](EXPERIMENTS.md#proposed-experiment-5--domain-isolation-and-sharing): does a DLB scheduling domain isolate one application from another? Two of our own processes run on one host — a driver **A** with known behavior and an observer **B** in a separate domain. A new program [share_probe.c](share_probe.c) provides both roles, so [order_bench.c](order_bench.c) and [reorder_bench.c](reorder_bench.c) stay unchanged. Sub-experiments 5a and 5c have been run. 5b (timing contention) is designed but not yet built; it is where we resume.

### 5a — Cross-domain counter reads (confidentiality): a channel exists

B, in its own scheduling domain, read the occupancy of A's input queue through `dlb_get_xstats` although it does not own that queue. The driver places no domain-ownership check on that call, and that is what the device does.

- **The read is faithful.** A cycled its ordered queue through a known occupancy schedule (10, 50, 25, 64, 5, 40, 20, 60 events, 300 ms each). B polled A's queue every 200 µs and matched A's programmed occupancy in **11,272 of 11,272 non-transition samples (100%)**, at every level.
- **The queue is discoverable.** In a sweep of all 32 queue IDs, A's input queue appeared as a foreign queue with a nonzero limit (64) and live occupancy, and its output queue with limit 512. B did not need to be told the ID.
- **It is fast.** About 0.64 µs per read, so B can sample at over a million reads per second.
- The scheduling domain does not isolate device counter reads.

![An observer in a separate domain recovers the driver's queue occupancy over time](smoke_results/artemisia-dlb-share-5a-srA6lG/occupancy-recovered.png)

[Ground truth](smoke_results/artemisia-dlb-share-5a-srA6lG/truth.csv) · [Observer samples](smoke_results/artemisia-dlb-share-5a-srA6lG/poll.csv) · [ID sweep](smoke_results/artemisia-dlb-share-5a-srA6lG/sweep.csv) · [Correlation](smoke_results/artemisia-dlb-share-5a-srA6lG/correlation.csv) · [Run log](smoke_results/artemisia-dlb-share-5a-srA6lG/run.log)

### 5c — Changing a device-wide setting across applications (integrity): partial protection

While A held an ordered queue on sequence-number group 0, B tried to change that group and, separately, the idle group.

| B's action while A holds group 0 | Result |
|---|---|
| Change group 0 (the group A is using) | Rejected: "Operation not permitted". An in-use group is protected. |
| Change idle group 1 from 64 to 128 | Succeeded, device-wide, without privilege. |
| Effect on A | None. A's queue still read 40 events at limit 64, and A finished normally. |

An in-use sequence-number group cannot be reconfigured, but an idle one can be changed by any process with access to the device node (as first seen in [Part 3](#part-3-runs-on-november-20-2026)). Group 1 was restored to 64. [Victim info](smoke_results/artemisia-dlb-5c-sDEjcE/A.info) · [Victim log](smoke_results/artemisia-dlb-5c-sDEjcE/A.log) · [Observer read of the victim](smoke_results/artemisia-dlb-5c-sDEjcE/B.poll.csv)

### 5b — Credit and arbiter timing contention: no slowdown channel

A victim measured its own round-trip DLB latency (send → worker → forward → consumer, one event in flight) 200,000 times under three conditions, with the victim and the attacker on separate physical cores: the attacker idle; the attacker flooding its own DLB pipeline in a separate domain (about 2 million events per second); and the attacker spinning on the CPU with no DLB traffic (the attribution control). Five interleaved repetitions, 1,000,000 samples per condition.

| Condition | Victim latency p50 (ns) | p99 (ns) | Shift vs baseline (p50) |
|---|---:|---:|---:|
| Attacker idle (baseline) | 1,597 | 1,862 | — |
| Attacker DLB flood (separate domain) | 1,459 | 1,706 | −138 |
| Attacker CPU-only load (control) | 1,525 | 1,675 | −72 |

![A busy neighbor shifts the victim's latency downward, not upward; the DLB flood and the CPU-only control both lower it](smoke_results/artemisia-dlb-5b-nNJPL4/latency-under-contention.png)

[Latency summary](smoke_results/artemisia-dlb-5b-nNJPL4/latency_summary.csv) · [Run log](smoke_results/artemisia-dlb-5b-nNJPL4/run.log) · [Attacker log](smoke_results/artemisia-dlb-5b-nNJPL4/attacker-dlb.log)

- **No contention slowdown.** A neighbor saturating the device did not raise the victim's latency. Both loads *lowered* it, the opposite of queue or credit contention.
- **The shift is a CPU power-state effect, not DLB.** The matched CPU-only load lowered the victim's latency too: a busy neighbor keeps the core and package in a higher-performance state. Because the control moves the same way, the shift is not evidence of a DLB channel.
- **A small DLB-versus-CPU gap remains.** The DLB flood lowered latency more than the CPU-only load (−138 vs −72 ns at the median), and this held across all five repetitions. It is a repeatable but small (about 4%) and confounded difference; separating a genuine device-level coupling from ordinary frequency scaling would need a frequency-pinned follow-up. It is a far weaker, noisier signal than the counter read in 5a.
- Under this test the scheduling domain isolates enqueue-to-dequeue timing: no co-tenant slowdown.

### Leakage demonstration: recovering a victim's workload from the 5a channel

Building on 5a, we tested whether the cross-domain read actually lets an observer infer a secret. A victim obliviously ran one of four ordered-queue workload classes — light, heavy, bursty, ramp — that differ only in how its queue occupancy changes over time. An observer in a separate domain recorded the victim's occupancy once every 200 µs, and a leave-one-out nearest-centroid classifier tried to recover the class from the trace alone. Twenty trials per class, three conditions.

| Condition | What the observer read | Class recovered (4-way) |
|---|---|---:|
| Leaky | the victim's own queue (the 5a channel) | **100%** (80 of 80) |
| Blind | an unallocated queue, not the victim's (attribution control) | 25% (chance) |
| Padded | the victim's queue, but the victim padded occupancy to a constant (mitigation) | 26% (chance) |

![Reading a neighbor's queue occupancy recovers its workload class perfectly; a blind observer and a padded victim both fall to chance](smoke_results/artemisia-dlb-leak-NB7FyX/leak-classification.png)

- **The channel carries the secret.** From occupancy alone the observer identified the victim's workload class perfectly; the confusion matrix is fully diagonal.
- **Attribution.** An observer co-located the same way but reading a queue that is not the victim's learned nothing (chance). The signal is specifically the cross-domain read of the victim's queue, not co-location or CPU contention.
- **Mitigation.** When the victim held its occupancy constant regardless of its workload, the observer fell to chance. Padding the observable — or not letting backlog accumulate in an ordered queue — closes the channel.
- This is a side channel on an oblivious victim, not a cooperative covert channel: the victim never tries to signal.

[Classification summary](smoke_results/artemisia-dlb-leak-NB7FyX/leak_summary.csv) · [Run log](smoke_results/artemisia-dlb-leak-NB7FyX/run.log) · [Job list](smoke_results/artemisia-dlb-leak-NB7FyX/jobs.tsv)

### What experiment 5 shows so far

| Statement | Status |
|---|---|
| A process can read another domain's queue occupancy and limit through the statistics call, faithfully and at high rate. | Measured (5a): 11,272 of 11,272 samples exact |
| The foreign queue is discoverable without being told its ID. | Measured (5a) |
| A sequence-number group in use cannot be reconfigured by another process. | Measured (5c) |
| An idle sequence-number group can be changed device-wide without privilege. | Measured (5c and Part 3) |
| Separate domains slow each other through credit or arbiter contention. | Measured false (5b): a saturating neighbor did not slow the victim; its latency moved down, like the CPU-only control. |
| A neighbor's activity shifts the victim's latency distribution. | Measured (5b): small (~4%), downward, and confounded with CPU frequency; far weaker than 5a. |
| The cross-domain read can be turned into an inference of a victim's secret, with a mitigation. | Measured (leakage step): 100% four-way recovery of the victim's workload class; chance for a blind observer and under padding. |

## Part 5. Performance: why the DLB helps (November 21, 2026)

Intel's claim is up to 96% lower latency at the same throughput for an Istio/Envoy ingress gateway using the DLB versus a software balancer. We reproduced the shape of that result with a matched microbenchmark and attributed it to two mechanisms. One producer hands numbered items to 8 worker threads, each pinned to its own core, each doing a fixed 4 µs of work per item. The only thing that differs between modes is how items reach the workers:

- **dlb** — the producer enqueues to a DLB load-balanced queue and the device hands each item to a free worker port (hardware dispatch).
- **mutex** — one shared queue behind a lock; workers pop from it (also self-balancing, but contends on the lock).
- **rr** — one queue per worker, items assigned round-robin (no lock, but no balancing).

Comparing dlb with mutex isolates the software dispatch and lock cost; comparing dlb and mutex with rr under worker imbalance isolates dynamic load balancing. Tooling: [lb_bench.c](lb_bench.c), [run_lb.sh](run_lb.sh), [analyze_lb.py](analyze_lb.py), [plot_lb.py](plot_lb.py). All work is this process's own; no device-wide setting changed.

### Throughput is similar; the difference is tail latency

| Mode | Maximum throughput (open loop) |
|---|---:|
| DLB | 1.79 M events/s |
| Shared locked queue | 1.80 M events/s |
| Static round-robin | 1.90 M events/s |

With balanced work, all three saturate the 8 workers at about the same rate. The DLB is not faster in raw throughput — its per-item hardware round trip costs a little. The advantage is in latency under load.

### Balanced load: the lock is the problem

p99 dispatch latency (producer enqueue to worker pickup), workers balanced:

| Offered load | DLB | Shared locked queue | Round-robin |
|---:|---:|---:|---:|
| 0.4 M/s | 1.1 µs | 7.2 µs | 3.9 µs |
| 0.8 M/s | 1.1 µs | 256 µs | 4.0 µs |
| 1.2 M/s | 1.0 µs | 273 µs | 7.6 µs |
| 1.6 M/s | 1.0 µs | 895 µs | 29 µs |

![p99 dispatch latency versus offered load: DLB stays near 1 microsecond while the locked queue and round-robin rise into milliseconds, and round-robin reaches hundreds of milliseconds under imbalance](smoke_results/artemisia-dlb-lb-dRoULG/latency-vs-load.png)

- The DLB holds p99 near 1 µs across the whole range. The shared locked queue's tail latency is 250–900 µs — hundreds of times higher — because eight workers and the producer contend on one lock. At 1.6 M/s that is about 99.9% lower latency with the DLB at matched throughput. This is the mechanism behind Intel's claim: the DLB removes the software balancer's lock.
- Round-robin has no lock and stays below the mutex, but still rises with load and sits well above the DLB.

### Imbalanced load: static assignment collapses

The same test with one of the eight workers running 4× slower (16 µs per item):

| Offered load | DLB | Shared locked queue | Round-robin |
|---:|---:|---:|---:|
| 0.8 M/s | 131 µs | 109 µs | 142,886 µs |
| 1.2 M/s | 131 µs | 499 µs | 218,527 µs |
| 1.6 M/s | 130 µs | 198 µs | 256,399 µs |

- Round-robin collapses: its p99 latency is 140–270 milliseconds, and its throughput is stuck at 0.50 M/s, because a fixed one-eighth of the work keeps going to the slow worker. The DLB and the pull-based locked queue route around the slow worker and keep p99 in the 0.1–0.5 ms range — a thousand times lower. This is the second mechanism: dynamic load balancing.

### What this says about the vendor claim

- The DLB's benefit is latency, not throughput, and it comes from two mechanisms we can separate: removing the software lock (balanced case, DLB vs the locked queue) and balancing work dynamically (imbalanced case, DLB vs round-robin). A large tail-latency reduction at the same throughput — the shape of Intel's up-to-96% claim — is reproduced and exceeded here (up to 99.9%).
- Limits: our software baselines are a simple locked queue and a naive static scheme. A production software balancer (sharded or lock-free) would land between them, so the exact percentage depends on the baseline. We measured dispatch latency for synthetic work, not a full Envoy ingress path.

[Summary](smoke_results/artemisia-dlb-lb-dRoULG/lb_summary.csv) · [Raw trials](smoke_results/artemisia-dlb-lb-dRoULG/lb.csv) · [Run log](smoke_results/artemisia-dlb-lb-dRoULG/run.log)

## What the results support

| Statement | Status |
|---|---|
| The sequence-number count sets the reorder storage and caps scheduled outstanding events. | Documented by Intel (Programmer Guide, page 67) |
| An ordered queue releases the ready results up to the next missing event, and the earliest missing event controls release. | Measured, 120 of 120 ordered trials |
| With event 0 held, the device delivers as many events as the queue's scheduled-event limit and then stops scheduling. Forwarding event 0 restores progress. | Measured in all 1,620 trials that offered more than the limit: 330 on November 19 and 1,290 on November 20 |
| The stop is not caused by credits, consumer queue depth, history entries, or the length of the observation. | Measured: no retries, and no change under any check |
| A forwarded event keeps counting against the queue's scheduled-event limit until every older event has been forwarded. | Measured through the device's counters. The guide's sentence that a released event no longer counts does not hold while an older event is outstanding. |
| With stock libdlb, the stop follows the configured sequence-number count. | Measured: 64, then 128, then 64 again on the same group |
| The stop is set by the scheduled-event limit, not by the sequence-number count itself. | Measured with limits of 48, 32 and 16 on a queue with 64 sequence numbers |
| The reorder storage imposes a separate cap of its own. | Cannot be tested through this driver, which rejects a limit above the sequence-number count |
| Physical layout, entry width, and size in bytes of the reorder storage. | Unresolved |

## Limits of these runs

- The device counters come from the driver's statistics call, which reads hardware registers. We rely on Intel's register names for their meaning.
- The counters are read a few microseconds after the observation ends, not at the same instant as the software counts.
- Every run used one process, one scheduling domain, and one thread on a machine that other users were also using.
- The lowered limits needed a patched private copy of libdlb. Stock libdlb cannot create that configuration.
- The two days used different CPUs (16, then 18 and 22). The counts do not depend on timing, but timings from different days are only loosely comparable.

## Next steps

The measurement work is complete: mechanism (experiments 1–4), the confidentiality side channel with a mitigation (experiment 5a and the leakage demonstration), the isolation controls (5b, 5c), and the performance comparison (Part 5) all have evidence behind them. What remains is the writeup package and cleanup, in priority order.

1. **Annotated pipeline and component diagram. _Done._** The report's centerpiece datapath figure — producer port → load-balanced queue → reorder/sequence-number logic → consumer port → device counters — marks which stages are **documented** (patent, spec, driver source) versus **measured by us**, with each finding pinned to the stage it probes. See [The DLB datapath at a glance](#the-dlb-datapath-at-a-glance) above; the figure is [datapath.png](datapath.png), drawn by [plot_datapath.py](plot_datapath.py).
2. **Refresh the plain-language report.** The [report doc](https://claude.ai/artifact/Fg1vwfeNrybwg9Vdu5BM8m) still calls the performance comparison the main remaining measurement. Fold in the Part 5 result (tail-latency story, headline table, the [latency figure](smoke_results/artemisia-dlb-lb-dRoULG/latency-vs-load.png)) and update "what's left."
3. **Update the experiment record.** [EXPERIMENTS.md](EXPERIMENTS.md) still lists experiments 3 and 4 as proposed; mark them completed.
4. **Restore the machine when the experiments end (needs the owner's sudo; do last).** Everything the runs changed is back at its default. Both sequence-number groups read 64 and no device resources were allocated when we checked on November 20. What remains from the [November 19 setup](smoke_results/artemisia-dlb-8.14.0-setup.txt) is the DLB driver loaded for this boot, its binding to 0000:78:00.0, and the account's access to `/dev/dlb0`. Any further experiments need these. At the end, `sudo rmmod dlb2` on Artemisia removes all three, and so does a reboot. Check afterward that `lspci -Dnnk -d 8086:2710` shows no driver on either device.

**Optional / stretch** (time permitting):

- **An availability lead not yet tested.** Whether one process can exhaust a group's sequence-number slots and deny another the ability to create ordered queues. 5c covered reconfiguration, not slot exhaustion.
- **Atomic / LOCKID scheduling mode.** The one scheduling mode we have not exercised.
- **A real-application victim for the leakage demo**, in place of the four synthetic workload classes.

## How to reproduce

The staging directory on Artemisia is the one in the [setup record](smoke_results/artemisia-dlb-8.14.0-setup.txt). Copy [reorder_bench.c](reorder_bench.c) and [run_reorder.sh](run_reorder.sh) to the host, choose an idle CPU on NUMA node 0, and run each set. The script builds the benchmark, logs checksums and both sequence-number settings, and prints the result directory.

```sh
work=/home/sbanaka/dlb-install-8.14.0.Zt43vb
bash run_reorder.sh gaps "$work" 16          # experiment 3, 20 µs windows
bash run_reorder.sh gaps "$work" 16 200      # experiment 3, 200 µs windows
bash run_reorder.sh window "$work" 16        # experiment 4, main sweep
bash run_reorder.sh window-checks "$work" 16 # experiment 4, checks
```

The November 20 runs each have their own script. Copy [run_reorder_sn.sh](run_reorder_sn.sh), [run_reorder_limit.sh](run_reorder_limit.sh) and [libdlb-qid-inflight-limit.patch](libdlb-qid-inflight-limit.patch) to the same directory on the host.

```sh
bash run_reorder_sn.sh "$work" 18     # sets group 1 to 128 and restores it: a device-wide change
bash run_reorder_limit.sh "$work" 22  # builds the private patched libdlb; no device-wide change
```

`run_reorder_sn.sh` replaces the `window-sn` set in `run_reorder.sh`, which was never used. The new script also runs the before and after phases, and it restores the setting if anything fails.

After copying a result directory into `smoke_results`, rebuild its summary and the figure locally. The November 20 folders hold one subfolder per phase or limit, and each is summarized separately.

```sh
python summarize_reorder.py smoke_results/artemisia-dlb-window-G1JnFH
python plot_reorder_window.py smoke_results/artemisia-dlb-window-G1JnFH
python summarize_reorder.py smoke_results/artemisia-dlb-sn-mLxJrR/2-changed
python summarize_reorder.py smoke_results/artemisia-dlb-limit-lJIX09/limit-16
```

Experiment 5 uses a separate program and launcher. On the host, from the directory that holds `share_probe.c`:

```sh
bash run_share.sh "$work"       # 5a waveform: driver + observer in separate domains
bash run_share_5b.sh "$work"    # 5b: victim latency under attacker DLB vs CPU load
bash run_leak.sh "$work"        # leakage demo: victim workload classes + observer
bash run_lb.sh "$work"          # performance: DLB vs software load balancers
```

Then locally, after copying each result folder into `smoke_results`:

```sh
python correlate_share.py smoke_results/artemisia-dlb-share-5a-srA6lG
python plot_share_5a.py smoke_results/artemisia-dlb-share-5a-srA6lG
python compare_5b.py smoke_results/artemisia-dlb-5b-nNJPL4
python plot_5b.py smoke_results/artemisia-dlb-5b-nNJPL4
python classify_leak.py smoke_results/artemisia-dlb-leak-NB7FyX
python plot_leak.py smoke_results/artemisia-dlb-leak-NB7FyX
python analyze_lb.py smoke_results/artemisia-dlb-lb-dRoULG
python plot_lb.py smoke_results/artemisia-dlb-lb-dRoULG
```

Files added: for experiments 3 and 4, [reorder_bench.c](reorder_bench.c), [run_reorder.sh](run_reorder.sh), [run_reorder_sn.sh](run_reorder_sn.sh), [run_reorder_limit.sh](run_reorder_limit.sh), [libdlb-qid-inflight-limit.patch](libdlb-qid-inflight-limit.patch), [summarize_reorder.py](summarize_reorder.py), [plot_reorder_window.py](plot_reorder_window.py); for experiment 5, [share_probe.c](share_probe.c), [run_share.sh](run_share.sh), [run_share_5b.sh](run_share_5b.sh), [run_leak.sh](run_leak.sh), [correlate_share.py](correlate_share.py), [plot_share_5a.py](plot_share_5a.py), [compare_5b.py](compare_5b.py), [plot_5b.py](plot_5b.py), [classify_leak.py](classify_leak.py), [plot_leak.py](plot_leak.py); for the performance comparison, [lb_bench.c](lb_bench.c), [run_lb.sh](run_lb.sh), [analyze_lb.py](analyze_lb.py), [plot_lb.py](plot_lb.py); and the result folders under [smoke_results](smoke_results/). The `summary.csv` files, the correlation, and the figures were generated locally from the downloaded data. The downloaded files match the server copies by checksum. The per-run CSV parts and the private library build from November 20 were left on the server.
