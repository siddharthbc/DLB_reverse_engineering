# Intel DLB 2.0 — reverse engineering and security analysis

**Research question**  
When tasks finish out of order, how does Intel DLB’s ordered mode change when results reach the next stage?

**What others tried**  
Lou et al. measured how fast DLB distributes work and showed how a network card can submit work directly to it. Intel’s manual describes how ordered queues restore submission order when workers forward their results. [ISCA 2025 paper](https://doi.org/10.1145/3695053.3731026) · [Intel DLB documentation](https://www.intel.com/content/www/us/en/download/686372/intel-dynamic-load-balancer.html)

**What we would do**  
Submit a small batch of numbered events and forward their results in reverse order. Compare what the next queue receives in ordered and unordered mode. Measure how long each result takes to arrive and check when the first result becomes visible. The project result is a measurement of the ordering cost on our course server.

The [experiment record](EXPERIMENTS.md) includes the Artemisia setup, measured results, and proposed tests for the DLB reorder window.

## Overview

This project began as the ordering experiment described below and grew into a full reverse-engineering and security characterization of the Intel DLB 2.0 *scheduling domain*. The complete study spans ten experiments across confidentiality, integrity, and availability, plus a performance evaluation.

**The primary writeup is the paper in [`paper/`](paper/) — [`main.pdf`](paper/main.pdf), source [`main.tex`](paper/main.tex); an HTML version is [`report.html`](report.html).** Detailed per-experiment results are in [PLAN_REVIEW.md](PLAN_REVIEW.md) (experiments 3–5 and performance) and [EXPERIMENT_6.md](EXPERIMENT_6.md) through [EXPERIMENT_10.md](EXPERIMENT_10.md). The annotated datapath figure is [datapath.png](datapath.png).

All experiments ran on `artemisia.ece.ncsu.edu` (Intel Xeon Gold 5420+, Sapphire Rapids) against Intel DLB 2.0 at PCI `0000:78:00.0` — with a second physical function at `0000:f5:00.0` for experiment 8 — on kernel 6.17.8 with the Intel DLB driver and `libdlb` 8.14.0.

## Reproducing the experiments

**Prerequisites (Linux course host).** An allocated Intel DLB 2.0 device node (`/dev/dlbN`); the Intel DLB driver and `libdlb` 8.14.0 loaded, with `dlb.h`/`libdlb.so` on the default compiler and linker paths; a C11 compiler; and — for the analysis and plotting scripts, which run locally — Python 3 with `numpy` and `matplotlib`. Build any benchmark with:

```sh
cc -O2 -std=c11 -Wall -Wextra -Werror <tool>.c -ldlb -pthread -lm -o <tool>
```

Each `run_*.sh` script runs on the Linux host, takes the staging directory as its first argument (and an idle CPU number where noted), logs SHA-256 checksums and device state before and after, and writes a timestamped result directory. The Python analyzers run locally after that result folder is copied into [`smoke_results/`](smoke_results/).

| Experiment | Tool(s) | Run script | Local analysis | Data folder under `smoke_results/` |
|---|---|---|---|---|
| Hardware / bring-up | `check_hardware.py`, `run_smoke.ps1` | `run_smoke.ps1` | — | `artemisia-dlb-8.14.0-setup.txt`, `artemisia-hardware-*.json`, `course-hosts-*/` |
| 1–2 Ordered vs. unordered delivery | `order_bench.c` | see §1–3 below | — | `artemisia-dlb-ordering-GmpX8L/`, `artemisia-dlb-controls-F8NTVM/` |
| 3 Reorder release (two gaps) | `reorder_bench.c` | `run_reorder.sh gaps "$work" <cpu>` | `summarize_reorder.py`, `plot_reorder_window.py` | `artemisia-dlb-gaps-M7xhtM/`, `artemisia-dlb-gaps-200us-J5yJgs/` |
| 4 Scheduled-event limit | `reorder_bench.c`, `libdlb-qid-inflight-limit.patch` | `run_reorder.sh window`/`window-checks`, `run_reorder_sn.sh`, `run_reorder_limit.sh` | `summarize_reorder.py`, `plot_reorder_window.py` | `artemisia-dlb-window-G1JnFH/`, `artemisia-dlb-window-checks-4IcxHd/`, `artemisia-dlb-sn-mLxJrR/`, `artemisia-dlb-limit-lJIX09/` |
| 5a Cross-domain counter read | `share_probe.c` | `run_share.sh "$work"` | `correlate_share.py`, `plot_share_5a.py` | `artemisia-dlb-share-5a-srA6lG/` |
| 5b Timing contention | `share_probe.c` | `run_share_5b.sh "$work"` | `compare_5b.py`, `plot_5b.py` | `artemisia-dlb-5b-nNJPL4/` |
| 5c Configuration integrity | `share_probe.c` | see [PLAN_REVIEW.md](PLAN_REVIEW.md) §5c | — | `artemisia-dlb-5c-sDEjcE/` |
| Leakage demo (workload class) | `share_probe.c` | `run_leak.sh "$work"` | `classify_leak.py`, `plot_leak.py` | `artemisia-dlb-leak-NB7FyX/` |
| 6 Input-queue ceiling | `queue_capacity.c` | `run_exp6.sh "$work"` | — | `exp6-full/` |
| 7 Resource enumeration + SN exhaustion | `resource_exhaust.c` | `run_exp7.sh "$work"` | — | `exp7-full/` |
| 8 Cross-PF isolation | `vf_isolation.c` | `run_exp8.sh "$work"` | — | `exp8-full/`, `exp8-phase-b/` |
| 9 Atomic / LOCKID counter | `atomic_probe.c` | `run_exp9.sh "$work"` | — | `exp9-full/` |
| 10 Realistic victim | `realistic_victim.c`, `share_probe.c` | `run_exp10.sh "$work"` | `classify_exp10.py` | `exp10-full/` |
| Performance (DLB vs. mutex vs. round-robin) | `lb_bench.c` | `run_lb.sh "$work"` | `analyze_lb.py`, `plot_lb.py` | `artemisia-dlb-lb-dRoULG/` |

The paper's 12 figures are regenerated by [`paper/gen_figures.py`](paper/gen_figures.py); the datapath figure by `plot_datapath.py`. Full per-experiment command lines are in the "How to reproduce" section of [PLAN_REVIEW.md](PLAN_REVIEW.md) and in Appendix E of the paper.

## Where to find the data

All raw data is committed in this repository under [`smoke_results/`](smoke_results/) (about 222 MB across 776 files — nothing is git-ignored). Each folder listed in the table above holds per-trial CSVs, a `run.log` with hardware/software metadata and SHA-256 checksums, and the generated summaries and figures. The largest is `exp10-full/` (360 observer traces, ~156 MB).

Runs were staged on Artemisia at:

```
artemisia.ece.ncsu.edu:/home/sbanaka/dlb-install-8.14.0.Zt43vb
```

That staging directory holds the Intel 8.14.0 build, the private patched `libdlb` (from `libdlb-qid-inflight-limit.patch`, experiment 4), and the untrimmed per-run CSV parts. Everything needed to *read* the results is already in the repo; the staging directory is only needed to *re-run* on the hardware, which also requires the DLB driver loaded and a device node allocated to your account (loading or unloading the driver needs the machine owner's `sudo`).

---

Sections 1–3 below are the detailed, step-by-step walkthrough for experiment 1 (ordered vs. unordered delivery).

## 1. Check Artemisia

SSH login as `sbanaka` worked on November 18, 2026. Artemisia reported an Intel Xeon Gold 5420+ and two Intel DLB 2.0 devices at `78:00.0` and `f5:00.0`. Both devices were unbound and no DLB device nodes were visible. [Initial inventory](smoke_results/artemisia-hardware-20261118T164936Z.json)

On November 19, we built Intel driver 8.14.0 and the matching `libdlb`, loaded the driver for the running boot, and verified read/write access to `/dev/dlb0` for `78:00.0`. [Setup command log](smoke_results/artemisia-dlb-8.14.0-setup.txt)

SSH also worked on Charnwood, Crux, Ookay, Skylark, Sunbird, Thunderbird, and Upgrade. None of those seven hosts exposed a DLB PCI device or device node. [Other host inventories](smoke_results/course-hosts-20261118T165129Z/summary.json)

From PowerShell in the `Final_Project` folder, use your usual course SSH account and sign in at the terminal prompt:

```powershell
Get-Content -Raw -LiteralPath .\dlb\check_hardware.py | ssh.exe -T artemisia.ece.ncsu.edu python3 -
```

If your SSH configuration does not select your Unity ID, use `YOUR_UNITY_ID@artemisia.ece.ncsu.edu`. The script reads the CPU name, the DLB PCI device IDs, the bound driver, and the permissions of any DLB device files. Actual access to an allocated DLB domain is checked when the benchmark starts.

To check the host, build, and run the four-event test in one SSH session, use the PowerShell runner. It saves the inventory, build output, and CSV in `dlb/smoke_results` when the lab has a readable and writable DLB node and a matching `libdlb` on the default compiler paths.

```powershell
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\dlb\run_smoke.ps1
```

If the account can see several device nodes, add `-Device N` with the course-assigned device number.

## 2. Build and try four events

Run these commands on the Linux course host after copying the `dlb` folder. The benchmark uses the Linux `libdlb` interface and needs a course-assigned DLB device node. A PCI device bound to `vfio-pci` by itself does not provide this interface. Use the header and library that match the driver installed by the course. If `dlb.h` and `libdlb.so` are in the default compiler and linker paths:

```sh
cd dlb
cc -O2 -std=c11 -Wall -Wextra -Werror order_bench.c -ldlb -pthread -o order_bench
```

If the lab provides them in a separate directory, add `-I/path/to/headers` and `-L/path/to/library` to the build command. For a shared library outside the system library path, set `LD_LIBRARY_PATH` to that directory when running the benchmark. The default build uses the two-argument attach calls in Intel's API. Add `-DDLB_ISCA_2025_LIBRARY` only for the ISCA 2025 artifact's modified library, which adds an argument to those calls. [Artifact source](https://github.com/ece-fast-lab/ISCA-2025-DLB/tree/main/src/dlb_8.9.0/libdlb)

Use the device number from the course allocation. For an assigned `/dev/dlb0`:

```sh
./order_bench --device 0 --mode both --batch 4 --trials 1 --csv smoke.csv
```

The experiment uses one application and one scheduling domain. Each input queue feeds several worker ports. Each port holds one event, so the program can forward events in reverse order across the ports while following each port’s completion rules.

```text
Submit    0  1  2  3
Forward   3  2  1  0
Ordered   0  1  2  3   expected at the output
```

Just before forwarding event 0, the program polls the output queue for a 20-microsecond window in both modes. This lets us check whether results 1–3 arrive while result 0 is still held. Unordered mode permits a different delivery order. The program records the observed order.

## 3. Collect results

Run batches of 2, 4, and 8 events. Keep the device and CPU placement fixed. To pin the program on a CPU available in your allocation, use `--cpu N`. Use a new CSV filename each time.

```sh
for batch in 2 4 8; do
    ./order_bench --device 0 --mode both --batch "$batch" --trials 30 \
        --csv "batch-${batch}.csv" || break
done
```

The program checks that every trial returns all event IDs once. Keep the CSV and the configuration printed to the terminal. Read these columns first:

| CSV column | How to use it |
| --- | --- |
| `output_rank` | Sort by this within a trial to get the order received. Rank 0 is the first result. |
| `forwards_at_receive` | A value below `batch` means the result arrived before event 0 was forwarded. |
| `output_recv_ns` | Time since the start of the trial. Use rank 0 to compare time to first result. |
| `end_to_end_ns` | Time from submitting this event to receiving its final result. |

For each mode and batch size, report the median and spread across trials. These times include API calls, polling, and the observation window.

If the ordered results arrive in sequence and the unordered results can appear earlier, the experiment shows the cost of waiting for the missing earlier result. If the modes look alike, keep the raw order and timing records and verify that the expected queue mode was configured. This run uses small batches. A claim about physical buffer size would require additional measurements that vary configured limits separately.

The benchmark compiled and linked in Ubuntu against the ISCA artifact's libdlb. The arguments, missing-device handling, ordering checks, and CSV were exercised locally. The timing results were then measured on Artemisia hardware using Intel libdlb 8.14.0. [Measured results](EXPERIMENTS.md#completed-experiment-1--reverse-forwarding-across-batch-sizes)
