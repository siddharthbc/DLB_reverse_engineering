#!/usr/bin/env bash
# Experiment 5b: does an attacker's DLB load in a SEPARATE scheduling domain raise a
# victim's DLB round-trip latency more than a matched CPU-only load on the same core?
# Victim and attacker are two of our own processes on different physical cores.
#
# Run this ON the DLB host, from the directory holding share_probe.c.
# Usage: run_share_5b.sh WORK [EVENTS] [REPS]
#   WORK     staging directory with library.path
#   EVENTS   round-trip latency samples per victim run [200000]
#   REPS     interleaved repetitions of {baseline, dlb, cpu} [5]
#
# Conditions, all measuring the victim's latency:
#   baseline  attacker idle
#   dlb       attacker floods its own DLB pipeline (separate domain)
#   cpu       attacker spins on the CPU only, no DLB traffic (attribution control)
# A DLB-specific timing channel shows up only if 'dlb' raises latency and 'cpu' does
# not. Neither process changes a device-wide setting.
set -euo pipefail
umask 077

work=${1:?WORK is required}
events=${2:-200000}
reps=${3:-5}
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

read -r cpuV cpuA <<<"$(python3 - <<'PY'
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
[[ -n "$cpuV" && -n "$cpuA" ]] || { echo "could not pick two idle cores" >&2; exit 1; }

run=$(mktemp -d "$work/reorder-5b.XXXXXX")
log="$run/run.log"
pci=$(basename "$(readlink -f /sys/class/dlb2/dlb$device/device)")
{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device: /dev/dlb$device, PCI $pci (NUMA node $(cat "/sys/bus/pci/devices/$pci/numa_node")), Intel DLB 8.14.0"
    echo "Victim CPU: $cpuV   Attacker CPU: $cpuA   events=$events reps=$reps"
    (cd "$here" && sha256sum share_probe.c share_probe run_share_5b.sh)
    sha256sum "$library/libdlb.so"
    echo
} | tee "$log"

APID=""
attacker_start() {  # attacker_start KIND
    LD_LIBRARY_PATH="$library" nohup "$bench" --role load --load "$1" --device "$device" \
        --cpu "$cpuA" --duration-ms 30000 > "$run/attacker-$1.log" 2>&1 &
    APID=$!
    sleep 0.4   # let the attacker ramp before the victim measures
}
attacker_stop() {
    [[ -n "$APID" ]] && { kill -INT "$APID" 2>/dev/null || true; wait "$APID" 2>/dev/null || true; }
    APID=""
}
victim() {  # victim COND REP
    LD_LIBRARY_PATH="$library" "$bench" --role latency --device "$device" --cpu "$cpuV" \
        --events "$events" --lat-csv "$run/lat-$1-rep$2.csv" >> "$log" 2>&1
}

for r in $(seq 1 "$reps"); do
    echo "== rep $r ==" | tee -a "$log"
    victim baseline "$r"
    attacker_start dlb; victim dlb "$r"; attacker_stop
    attacker_start cpu; victim cpu "$r"; attacker_stop
done

{
    echo "Sequence numbers after: group0=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group0_sns_per_queue) group1=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group1_sns_per_queue)"
    printf 'Free domains after: %s/%s\n' "$(cat /sys/class/dlb2/dlb$device/device/avail_resources/num_sched_domains)" "$(cat /sys/class/dlb2/dlb$device/device/total_resources/num_sched_domains)"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
