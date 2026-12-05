#!/usr/bin/env bash
# Experiment 9: atomic / LOCKID scheduling mode — cross-domain counter probe.
# Run this ON the DLB host, from the directory holding atomic_probe.c.
# Usage: run_exp9.sh WORK [TRIALS]
#
# Tests whether the atomic scheduling mode's device-global LOCKID flow table
# and atomic-specific xstats (ATM_ACTIVE, ATQ_ENQ_CNT, ATM_TOT_ENQ) are
# readable from a separate scheduling domain — a potential second leakage
# surface beyond the inflight counter channel in experiment 5a.
#
# Phase A: flow-pinning characterization (standalone, 1 run).
# Phase B: same-PF cross-domain counter sweep with all 11 queue selectors
#          and 4 port selectors (TRIALS victim/observer pairs).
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

bench="$here/atomic_probe"
if [[ ! -x "$bench" || "$here/atomic_probe.c" -nt "$bench" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/atomic_probe.c" \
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

run=$(mktemp -d "$work/exp9.XXXXXX")
log="$run/run.log"
csv="$run/exp9_summary.csv"

pci=$(basename "$(readlink -f /sys/class/dlb2/dlb$device/device)")
{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device: /dev/dlb$device, PCI $pci, NUMA $(cat /sys/bus/pci/devices/$pci/numa_node)"
    echo "CPU A: $cpu_a   CPU B: $cpu_b   trials=$trials"
    (cd "$here" && sha256sum atomic_probe.c atomic_probe run_exp9.sh)
    sha256sum "$library/libdlb.so"
    echo
} | tee "$log"

# ---- Phase A: flow-pinning characterization ----
echo "=== Phase A: flow-pinning characterization ===" | tee -a "$log"
flow_csv="$run/flow_map.csv"
flow_out=$(LD_LIBRARY_PATH="$library" timeout --kill-after=10s 30s \
    "$bench" flowtest "$device" "$cpu_a" "$flow_csv" 2>>"$log") || {
    echo "FLOWTEST FAILED" | tee -a "$log" >&2
}
echo "$flow_out" >> "$log"
echo "$flow_out" | tee -a "$log"
echo

# ---- Phase B: cross-domain counter sweep (atomic queue) ----
echo "=== Phase B: cross-domain counter sweep (atomic queue, $trials trials) ===" | tee -a "$log"

echo "trial,readable_queues,victim_queue,victim_visible,victim_parked,victim_flows,atm_new,obs_inflight,obs_atm_active,obs_atq_enq,obs_ldb_enq,obs_atm_tot" > "$csv"

run_trial() {
    local trial=$1
    local info="$run/info-trial${trial}.tmp"
    local stop="$run/stop-trial${trial}.tmp"
    local sweep="$run/sweep-trial${trial}.csv"
    rm -f "$info" "$stop"

    echo "trial=$trial" | tee -a "$log"

    # Start victim in background
    LD_LIBRARY_PATH="$library" "$bench" victim "$device" "$cpu_a" "$info" "$stop" \
        >> "$log" 2>&1 &
    local vpid=$!

    # Run observer (waits for info, sweeps, signals stop)
    local out
    out=$(LD_LIBRARY_PATH="$library" timeout --kill-after=10s 60s \
        "$bench" observer "$device" "$cpu_b" "$info" "$stop" "$sweep" \
        2>>"$log") || {
        echo "OBSERVER FAILED trial=$trial" | tee -a "$log" >&2
        kill "$vpid" 2>/dev/null; wait "$vpid" 2>/dev/null
        rm -f "$info" "$stop"
        return 1
    }
    echo "$out" >> "$log"

    wait "$vpid" 2>/dev/null || true
    rm -f "$info" "$stop"

    local result_line
    result_line=$(echo "$out" | grep '^result:' | head -1 || true)
    if [[ -n "$result_line" ]]; then
        local rq vq vvis vp vf an oi oa oaq ole oat
        rq=$(echo "$result_line" | grep -o 'readable_queues=[0-9]*' | cut -d= -f2)
        vq=$(echo "$result_line" | grep -o 'victim_queue=[0-9]*' | cut -d= -f2)
        vvis=$(echo "$result_line" | grep -o 'victim_visible=[0-9]*' | cut -d= -f2)
        vp=$(echo "$result_line" | grep -o 'victim_parked=[0-9-]*' | cut -d= -f2)
        vf=$(echo "$result_line" | grep -o 'victim_flows=[0-9-]*' | cut -d= -f2)
        an=$(echo "$result_line" | grep -o 'atm_new=[0-9]*' | cut -d= -f2)
        oi=$(echo "$result_line" | grep -o 'obs_inflight=[0-9-]*' | cut -d= -f2)
        oa=$(echo "$result_line" | grep -o 'obs_atm_active=[0-9-]*' | cut -d= -f2)
        oaq=$(echo "$result_line" | grep -o 'obs_atq_enq=[0-9-]*' | cut -d= -f2)
        ole=$(echo "$result_line" | grep -o 'obs_ldb_enq=[0-9-]*' | cut -d= -f2)
        oat=$(echo "$result_line" | grep -o 'obs_atm_tot=[0-9-]*' | cut -d= -f2)
        echo "$trial,$rq,$vq,$vvis,$vp,$vf,$an,$oi,$oa,$oaq,$ole,$oat" >> "$csv"
        echo "  readable=$rq victim_visible=$vvis atm_new=$an" | tee -a "$log"
    else
        echo "$trial,,,,,,,,,,,PARSE_ERROR" >> "$csv"
        echo "  PARSE ERROR" | tee -a "$log"
    fi
}

for t in $(seq 0 $((trials - 1))); do
    run_trial "$t"
done

{
    echo
    echo "=== Final verification ==="
    printf 'dlb%s free domains: %s/%s\n' "$device" \
        "$(cat /sys/class/dlb2/dlb$device/device/avail_resources/num_sched_domains)" \
        "$(cat /sys/class/dlb2/dlb$device/device/total_resources/num_sched_domains)"
    echo "rows: $(($(wc -l < "$csv") - 1))"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
