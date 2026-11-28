#!/usr/bin/env bash
# Experiment 5a launcher: run two processes on one authorized host - a driver that
# cycles its ordered queue through a known occupancy schedule (ground truth), and an
# observer in a SEPARATE scheduling domain that reads device counters across domains
# and polls the driver's queue over time. Collects both for offline correlation.
#
# Run this ON the DLB host, from the directory holding share_probe.c.
# Usage: run_share.sh WORK [SCHEDULE] [PLATEAU_MS]
#   WORK        staging directory with library.path
#   SCHEDULE    comma-separated occupancy levels, each 1..64 [10,50,25,64,5,40,20,60]
#   PLATEAU_MS  how long each level is held [300]
#
# Neither process changes a device-wide setting. The observer only reads counters.
set -euo pipefail
umask 077

work=${1:?WORK is required}
schedule=${2:-10,50,25,64,5,40,20,60}
plateau_ms=${3:-300}
device=0

here=$(dirname -- "$(realpath -- "$0")")
library=$(cat "$work/library.path")
[[ -r "$library/libdlb.so" && -r "$library/dlb.h" ]] || { echo "libdlb not found in $library" >&2; exit 1; }
[[ -c /dev/dlb$device && -r /dev/dlb$device && -w /dev/dlb$device ]] ||
    { echo "/dev/dlb$device is not readable and writable by $(id -un)" >&2; exit 1; }

bench="$here/share_probe"
if [[ ! -x "$bench" || "$here/share_probe.c" -nt "$bench" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/share_probe.c" \
        -L"$library" -ldlb -pthread -o "$bench"
fi

# Two quiet physical cores on NUMA node 0, sampled just before the run.
read -r cpuA cpuB <<<"$(python3 - <<'PY'
import time
pairs = [(18,74),(22,78),(20,76),(24,80),(2,58),(26,82)]
def snap():
    out = {}
    for line in open('/proc/stat'):
        p = line.split()
        if p[0].startswith('cpu') and p[0][3:].isdigit():
            v = list(map(int, p[1:9])); out[int(p[0][3:])] = (sum(v), v[3] + v[4])
    return out
a = snap(); time.sleep(3); b = snap()
online = set(b)
use = {c: 100.0*(1-(b[c][1]-a[c][1])/max(1, b[c][0]-a[c][0])) for c in b}
cand = [p for p in pairs if p[0] in online and p[1] in online]
quiet = [p for p in cand if max(use[p[0]], use[p[1]]) <= 3.0]
pick = quiet if len(quiet) >= 2 else cand
print(pick[0][0], pick[1][0])
PY
)"
[[ -n "$cpuA" && -n "$cpuB" ]] || { echo "could not pick two idle cores" >&2; exit 1; }

run=$(mktemp -d "$work/reorder-share.XXXXXX")
log="$run/run.log"
pci=$(basename "$(readlink -f /sys/class/dlb2/dlb$device/device)")
levels=$(tr ',' '\n' <<<"$schedule" | grep -c .)
dur=$(( levels * (plateau_ms + 200) + 2000 ))
{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device: /dev/dlb$device, PCI $pci (NUMA node $(cat "/sys/bus/pci/devices/$pci/numa_node")), Intel DLB 8.14.0"
    echo "Driver CPU: $cpuA   Observer CPU: $cpuB"
    echo "Schedule: $schedule   Plateau ms: $plateau_ms   Observer poll ms: $dur"
    (cd "$here" && sha256sum share_probe.c share_probe run_share.sh)
    sha256sum "$library/libdlb.so"
    echo "Sequence numbers before: group0=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group0_sns_per_queue) group1=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group1_sns_per_queue)"
    echo
} | tee "$log"

stop="$run/stop"
LD_LIBRARY_PATH="$library" setsid nohup "$bench" --role driver --device "$device" --cpu "$cpuA" \
    --schedule "$schedule" --plateau-ms "$plateau_ms" --truth-csv "$run/truth.csv" \
    --info "$run/driver.info" --stop "$stop" > "$run/driver.log" 2>&1 &
dpid=$!
for _ in $(seq 1 150); do [[ -s "$run/driver.info" ]] && break; sleep 0.1; done
if [[ ! -s "$run/driver.info" ]]; then
    echo "driver did not reach its first plateau; see driver.log" | tee -a "$log" >&2
    cat "$run/driver.log" | tee -a "$log" >&2
    kill "$dpid" 2>/dev/null || true
    exit 1
fi
qid=$(sed -n 's/^in_queue=//p' "$run/driver.info")
echo "Driver in_queue (observer target): $qid" | tee -a "$log"

LD_LIBRARY_PATH="$library" setsid nohup "$bench" --role observer --device "$device" --cpu "$cpuB" \
    --target-qid "$qid" --duration-ms "$dur" --sample-us 200 \
    --sweep-csv "$run/sweep.csv" --poll-csv "$run/poll.csv" > "$run/observer.log" 2>&1 &
opid=$!
wait "$dpid" || { echo "driver failed; see driver.log" | tee -a "$log" >&2; touch "$stop"; wait "$opid" 2>/dev/null || true; exit 1; }
wait "$opid" 2>/dev/null || true

{
    echo "--- driver.log ---"; cat "$run/driver.log"
    echo "--- observer.log ---"; cat "$run/observer.log"
    echo "Sequence numbers after: group0=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group0_sns_per_queue) group1=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group1_sns_per_queue)"
    printf 'Free domains after: %s/%s\n' "$(cat /sys/class/dlb2/dlb$device/device/avail_resources/num_sched_domains)" "$(cat /sys/class/dlb2/dlb$device/device/total_resources/num_sched_domains)"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
