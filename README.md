# Intel DLB ordering experiment

**Research question**  
When tasks finish out of order, how does Intel DLB’s ordered mode change when results reach the next stage?

**What others tried**  
Lou et al. measured how fast DLB distributes work and showed how a network card can submit work directly to it. Intel’s manual describes how ordered queues restore submission order when workers forward their results. [ISCA 2025 paper](https://doi.org/10.1145/3695053.3731026) · [Intel DLB documentation](https://www.intel.com/content/www/us/en/download/686372/intel-dynamic-load-balancer.html)

**What we would do**  
Submit a small batch of numbered events and forward their results in reverse order. Compare what the next queue receives in ordered and unordered mode. Measure how long each result takes to arrive and check when the first result becomes visible. The project result is a measurement of the ordering cost on our course server.

The [experiment record](EXPERIMENTS.md) includes the Artemisia setup, measured results, and proposed tests for the DLB reorder window.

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
