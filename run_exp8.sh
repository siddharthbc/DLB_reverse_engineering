#!/usr/bin/env bash
# Experiment 8: device-level isolation test (PF-to-PF, proxy for VF isolation).
# Run this ON the DLB host, from the directory holding vf_isolation.c.
# Usage: run_exp8.sh WORK [TRIALS]
#
# Tests whether a process on one DLB physical function can read the counter
# state of a victim on a different PF — the same counter sweep from experiment
# 5a but across device boundaries.
#
# Phase A (control): victim and observer both on dlb0 (same PF). Confirms
#         the 5a cross-domain leak still works as a positive control.
# Phase B (isolation test): victim on dlb0, observer on dlb1. If the
#         observer cannot see the victim's counters, PF-level (and by
#         extension VF-level) isolation blocks the channel.
#
# SR-IOV VFs are not enabled (requires sudo); two separate PFs provide
# equivalent hardware-level isolation for this counter-read test.
set -euo pipefail
umask 077

work=${1:?WORK is required}
trials=${2:-15}
device_a=0   # victim and observer both use this PF (only one accessible)

here=$(dirname -- "$(realpath -- "$0")")
library=$(cat "$work/library.path")
[[ -r "$library/libdlb.so" && -r "$library/dlb.h" ]] || { echo "libdlb not found" >&2; exit 1; }
[[ -c /dev/dlb$device_a && -r /dev/dlb$device_a && -w /dev/dlb$device_a ]] ||
    { echo "/dev/dlb$device_a not accessible" >&2; exit 1; }

# Check if dlb1 is accessible for cross-PF test
device_b=1
cross_pf=false
if [[ -c /dev/dlb$device_b && -r /dev/dlb$device_b && -w /dev/dlb$device_b ]]; then
    cross_pf=true
fi

bench="$here/vf_isolation"
if [[ ! -x "$bench" || "$here/vf_isolation.c" -nt "$bench" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/vf_isolation.c" \
        -L"$library" -ldlb -pthread -o "$bench"
fi

# Pick two idle CPUs on node 0
read -r cpu_a cpu_b <<<"$(python3 - <<'PY'
import time
node0 = list(range(0, 28))
def snap():
    out = {}
    for line in open('/proc/stat'):
        p = line.split()
        if p[0].startswith('cpu') and p[0][3:].isdigit():
            v = list(map(int, p[1:9])); out[int(p[0][3:])] = (sum(v), v[3] + v[4])
    return out
a = snap(); time.sleep(3); b = snap()
use = {c: 100.0*(1-(b[c][1]-a[c][1])/max(1, b[c][0]-a[c][0])) for c in b}
idle = [c for c in node0 if c in use and use[c] <= 6.0]
print(idle[0], idle[1]) if len(idle) >= 2 else print("", "")
PY
)"
[[ -n "$cpu_a" && -n "$cpu_b" ]] || { echo "could not find two idle cores" >&2; exit 1; }

run=$(mktemp -d "$work/exp8.XXXXXX")
log="$run/run.log"
csv="$run/exp8_summary.csv"

pci_a=$(basename "$(readlink -f /sys/class/dlb2/dlb$device_a/device)")
{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device A: /dev/dlb$device_a, PCI $pci_a, NUMA $(cat /sys/bus/pci/devices/$pci_a/numa_node)"
    echo "Cross-PF available: $cross_pf"
    if $cross_pf; then
        pci_b=$(basename "$(readlink -f /sys/class/dlb2/dlb$device_b/device)")
        echo "Device B: /dev/dlb$device_b, PCI $pci_b, NUMA $(cat /sys/bus/pci/devices/$pci_b/numa_node)"
    fi
    echo "CPU A: $cpu_a   CPU B: $cpu_b   trials=$trials"
    echo "SR-IOV VFs: $(cat /sys/class/dlb2/dlb$device_a/device/sriov_numvfs)/$(cat /sys/class/dlb2/dlb$device_a/device/sriov_totalvfs)"
    (cd "$here" && sha256sum vf_isolation.c vf_isolation run_exp8.sh)
    sha256sum "$library/libdlb.so"
    echo
} | tee "$log"

echo "trial,phase,observer_dev,victim_dev,same_device,readable_queues,victim_queue,victim_visible,victim_parked" > "$csv"

run_trial() {  # run_trial TRIAL PHASE OBS_DEV VIC_DEV OBS_CPU VIC_CPU
    local trial=$1 phase=$2 obs_dev=$3 vic_dev=$4 obs_cpu=$5 vic_cpu=$6
    local info="$run/info-${phase}-${trial}.tmp"
    local stop="$run/stop-${phase}-${trial}.tmp"
    local sweep="$run/sweep-${phase}-trial${trial}.csv"
    rm -f "$info" "$stop"

    echo "trial=$trial phase=$phase victim=dlb$vic_dev observer=dlb$obs_dev" | tee -a "$log"

    # Start victim in background
    LD_LIBRARY_PATH="$library" "$bench" victim "$vic_dev" "$vic_cpu" "$info" "$stop" \
        >> "$log" 2>&1 &
    local vpid=$!

    # Run observer (it waits for info, sweeps, then signals stop)
    local out
    out=$(LD_LIBRARY_PATH="$library" timeout --kill-after=10s 30s \
        "$bench" observer "$obs_dev" "$obs_cpu" "$info" "$stop" "$sweep" "$vic_dev" \
        2>>"$log") || {
        echo "OBSERVER FAILED phase=$phase trial=$trial" | tee -a "$log" >&2
        kill "$vpid" 2>/dev/null; wait "$vpid" 2>/dev/null
        rm -f "$info" "$stop"
        return 1
    }
    echo "$out" >> "$log"

    # Wait for victim to exit
    wait "$vpid" 2>/dev/null || true
    rm -f "$info" "$stop"

    # Parse result line
    local result_line
    result_line=$(echo "$out" | grep '^result:' | head -1 || true)
    if [[ -n "$result_line" ]]; then
        # Extract fields
        local obs_d vic_d same_d readable vq vvis vparked
        obs_d=$(echo "$result_line" | grep -o 'observer_dev=[0-9]*' | cut -d= -f2)
        vic_d=$(echo "$result_line" | grep -o 'victim_dev=[0-9]*' | cut -d= -f2)
        same_d=$(echo "$result_line" | grep -o 'same_device=[0-9]*' | cut -d= -f2)
        readable=$(echo "$result_line" | grep -o 'readable_queues=[0-9]*' | cut -d= -f2)
        vq=$(echo "$result_line" | grep -o 'victim_queue=[0-9]*' | cut -d= -f2)
        vvis=$(echo "$result_line" | grep -o 'victim_visible=[0-9]*' | cut -d= -f2)
        vparked=$(echo "$result_line" | grep -o 'victim_parked=[0-9]*' | cut -d= -f2)
        echo "$trial,$phase,$obs_d,$vic_d,$same_d,$readable,$vq,$vvis,$vparked" >> "$csv"
        echo "  readable=$readable victim_visible=$vvis" | tee -a "$log"
    else
        echo "$trial,$phase,,,,,,,PARSE_ERROR" >> "$csv"
        echo "  PARSE ERROR" | tee -a "$log"
    fi
}

# Phase A: same-PF cross-domain (both on dlb0, separate domains)
echo "=== Phase A: same-PF cross-domain (victim=dlb$device_a, observer=dlb$device_a) ===" | tee -a "$log"
for t in $(seq 0 $((trials - 1))); do
    run_trial "$t" "same_pf" "$device_a" "$device_a" "$cpu_b" "$cpu_a"
done

# Phase B: cross-PF isolation (victim=dlb0, observer=dlb1) — only if accessible
if $cross_pf; then
    echo "=== Phase B: cross-PF isolation (victim=dlb$device_a, observer=dlb$device_b) ===" | tee -a "$log"
    for t in $(seq 0 $((trials - 1))); do
        run_trial "$t" "cross_pf" "$device_b" "$device_a" "$cpu_b" "$cpu_a"
    done
else
    echo "=== Phase B: SKIPPED — /dev/dlb$device_b not accessible (no ACL for $(id -un)) ===" | tee -a "$log"
    echo "To run cross-PF: ask machine owner to add $(id -un) to /dev/dlb$device_b ACL" | tee -a "$log"
fi

{
    echo
    echo "=== Final verification ==="
    printf 'dlb%s free domains: %s/%s\n' "$device_a" \
        "$(cat /sys/class/dlb2/dlb$device_a/device/avail_resources/num_sched_domains)" \
        "$(cat /sys/class/dlb2/dlb$device_a/device/total_resources/num_sched_domains)"
    if $cross_pf; then
        printf 'dlb%s free domains: %s/%s\n' "$device_b" \
            "$(cat /sys/class/dlb2/dlb$device_b/device/avail_resources/num_sched_domains)" \
            "$(cat /sys/class/dlb2/dlb$device_b/device/total_resources/num_sched_domains)"
    fi
    echo "rows: $(($(wc -l < "$csv") - 1))"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
