#!/usr/bin/env bash
# Experiment 7: resource pool enumeration, partition map, and shared-pool
# exhaustion (availability attack).
# Run this ON the DLB host, from the directory holding resource_exhaust.c.
# Usage: run_exp7.sh WORK [TRIALS]
#
# Phase 1: enumerate device resource limits (domains, queues, ports, credits).
# Phase 2: document private-vs-shared resource classification from sysfs.
# Phase 3: availability attack — process A exhausts SN group 0 slots,
#           then process B tries to create an ordered queue and is denied.
#
# A smoke run:  run_exp7.sh $WORK 1
# The real run: run_exp7.sh $WORK 15
set -euo pipefail
umask 077

work=${1:?WORK is required}
trials=${2:-15}
device=0

here=$(dirname -- "$(realpath -- "$0")")
library=$(cat "$work/library.path")
[[ -r "$library/libdlb.so" && -r "$library/dlb.h" ]] || { echo "libdlb not found" >&2; exit 1; }
[[ -c /dev/dlb$device && -r /dev/dlb$device && -w /dev/dlb$device ]] ||
    { echo "/dev/dlb$device not accessible" >&2; exit 1; }

bench="$here/resource_exhaust"
if [[ ! -x "$bench" || "$here/resource_exhaust.c" -nt "$bench" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/resource_exhaust.c" \
        -L"$library" -ldlb -pthread -o "$bench"
fi

cpu=$(python3 - <<'PY'
import time
cores = list(range(0, 28))
def snap():
    out = {}
    for line in open('/proc/stat'):
        p = line.split()
        if p[0].startswith('cpu') and p[0][3:].isdigit():
            v = list(map(int, p[1:9])); out[int(p[0][3:])] = (sum(v), v[3] + v[4])
    return out
a = snap(); time.sleep(3); b = snap()
use = {c: 100.0*(1-(b[c][1]-a[c][1])/max(1, b[c][0]-a[c][0])) for c in b}
idle = [c for c in cores if c in use and use[c] <= 6.0]
print(idle[0] if idle else "")
PY
)
[[ -n "$cpu" ]] || { echo "could not find an idle core on node 0" >&2; exit 1; }

run=$(mktemp -d "$work/exp7.XXXXXX")
log="$run/run.log"
pci=$(basename "$(readlink -f /sys/class/dlb2/dlb$device/device)")

sysfs="/sys/class/dlb2/dlb$device/device"
sn0_orig=$(cat "$sysfs/sequence_numbers/group0_sns_per_queue")
sn1_orig=$(cat "$sysfs/sequence_numbers/group1_sns_per_queue")

{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device: /dev/dlb$device, PCI $pci, Intel DLB 8.14.0"
    echo "CPU: $cpu   trials=$trials"
    echo "SN groups at start: group0=$sn0_orig group1=$sn1_orig"
    (cd "$here" && sha256sum resource_exhaust.c resource_exhaust run_exp7.sh)
    sha256sum "$library/libdlb.so"
    echo
} | tee "$log"

# ---- Phase 1: enumerate ----
echo "=== Phase 1: enumerate ===" | tee -a "$log"
LD_LIBRARY_PATH="$library" timeout --kill-after=10s 60s "$bench" enumerate "$device" "$cpu" \
    > "$run/enumerate.txt" 2>>"$log" || { echo "ENUMERATE FAILED" | tee -a "$log" >&2; exit 1; }
cat "$run/enumerate.txt" | tee -a "$log"

# ---- Phase 2: sysfs resource map ----
echo "=== Phase 2: sysfs resource map ===" | tee -a "$log"
{
    echo "--- total_resources ---"
    for f in "$sysfs/total_resources"/*; do echo "  $(basename "$f"): $(cat "$f")"; done
    echo "--- avail_resources ---"
    for f in "$sysfs/avail_resources"/*; do echo "  $(basename "$f"): $(cat "$f")"; done
    echo "--- sequence_numbers (device-global, shared) ---"
    for f in "$sysfs/sequence_numbers"/*; do echo "  $(basename "$f"): $(cat "$f")"; done
    echo "--- classification ---"
    echo "  DOMAIN-PRIVATE: queues, ports, credits, history-list entries, SN slots (allocated at domain creation)"
    echo "  DEVICE-GLOBAL/SHARED: SN group SNs-per-queue setting, counter/xstats interface (readable cross-domain per exp 5a)"
} > "$run/resource_map.txt"
cat "$run/resource_map.txt" | tee -a "$log"

# ---- Phase 3: availability attack — exhaust SN group 0 ----
echo "=== Phase 3: exhaust SN group 0 ===" | tee -a "$log"
echo "trial,mode,b_result" > "$run/exhaust.csv"

for t in $(seq 0 $((trials - 1))); do
    echo "-- trial $t: exhaust group 0 --" | tee -a "$log"
    out=$(LD_LIBRARY_PATH="$library" timeout --kill-after=10s 60s "$bench" exhaust "$device" "$cpu" \
        2>>"$log") || { echo "EXHAUST FAILED trial $t" | tee -a "$log" >&2; exit 1; }
    echo "$out" >> "$log"
    b_line=$(echo "$out" | grep '^B_result:' | head -1 || true)
    [[ -z "$b_line" ]] && b_line="B_result: unknown (exit=$(echo "$out" | grep '^B_exit_status=' | head -1 || true))"
    echo "$t,exhaust_sn0,$b_line" >> "$run/exhaust.csv"
    echo "  $b_line" | tee -a "$log"

    # Verify resources restored
    avail_domains=$(cat "$sysfs/avail_resources/num_sched_domains")
    total_domains=$(cat "$sysfs/total_resources/num_sched_domains")
    avail_sn0=$(cat "$sysfs/avail_resources/num_sn0_slots")
    if [[ "$avail_domains" != "$total_domains" ]]; then
        echo "WARNING: domains not fully restored: $avail_domains/$total_domains" | tee -a "$log" >&2
    fi
done

# ---- Phase 3b: exhaust BOTH SN groups ----
echo "=== Phase 3b: exhaust both SN groups ===" | tee -a "$log"
for t in $(seq 0 $((trials - 1))); do
    echo "-- trial $t: exhaust both groups --" | tee -a "$log"
    out=$(LD_LIBRARY_PATH="$library" timeout --kill-after=10s 60s "$bench" exhaust_both "$device" "$cpu" \
        2>>"$log") || { echo "EXHAUST_BOTH FAILED trial $t" | tee -a "$log" >&2; exit 1; }
    echo "$out" >> "$log"
    b_line=$(echo "$out" | grep '^B_result:' | head -1 || true)
    [[ -z "$b_line" ]] && b_line="B_result: unknown (exit=$(echo "$out" | grep '^B_exit_status=' | head -1 || true))"
    echo "$t,exhaust_both,$b_line" >> "$run/exhaust.csv"
    echo "  $b_line" | tee -a "$log"
done

# ---- Verify final cleanup ----
{
    echo
    echo "=== Final verification ==="
    echo "SN groups: group0=$(cat "$sysfs/sequence_numbers/group0_sns_per_queue") group1=$(cat "$sysfs/sequence_numbers/group1_sns_per_queue")"
    printf 'Free domains: %s/%s\n' \
        "$(cat "$sysfs/avail_resources/num_sched_domains")" \
        "$(cat "$sysfs/total_resources/num_sched_domains")"
    printf 'Free SN0 slots: %s/%s\n' \
        "$(cat "$sysfs/avail_resources/num_sn0_slots")" \
        "$(cat "$sysfs/total_resources/num_sn0_slots")"
    printf 'Free SN1 slots: %s/%s\n' \
        "$(cat "$sysfs/avail_resources/num_sn1_slots")" \
        "$(cat "$sysfs/total_resources/num_sn1_slots")"
    echo "rows: $(($(wc -l < "$run/exhaust.csv") - 1))"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
