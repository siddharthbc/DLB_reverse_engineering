#!/usr/bin/env bash
# Performance comparison: Intel DLB hardware load balancing vs two software balancers
# (a shared locked queue, and static round-robin), to explain the DLB's advantage.
# Run this ON the DLB host, from the directory holding lb_bench.c.
# Usage: run_lb.sh WORK [EVENTS] [WORK_NS] [WORKERS]
#
# Three phases, all with the same workers / per-item work:
#   A  throughput: open loop, each mode's maximum events/sec
#   B  latency vs offered load, balanced workers
#   C  latency vs offered load, one worker 4x slower (tests dynamic balancing)
# dlb vs mutex isolates software dispatch + lock cost; {dlb,mutex} vs rr isolates
# load balancing. All work is this process's own; no device-wide setting changes.
set -euo pipefail
umask 077

work=${1:?WORK is required}
events=${2:-200000}
work_ns=${3:-4000}
workers=${4:-8}
device=0
trials=5
rates="400 800 1200 1600 1800"

here=$(dirname -- "$(realpath -- "$0")")
library=$(cat "$work/library.path")
[[ -r "$library/libdlb.so" && -r "$library/dlb.h" ]] || { echo "libdlb not found" >&2; exit 1; }
[[ -c /dev/dlb$device && -r /dev/dlb$device && -w /dev/dlb$device ]] ||
    { echo "/dev/dlb$device not accessible" >&2; exit 1; }

bench="$here/lb_bench"
if [[ ! -x "$bench" || "$here/lb_bench.c" -nt "$bench" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/lb_bench.c" \
        -L"$library" -ldlb -pthread -o "$bench"
fi

# Need workers+1 idle physical cores on NUMA node 0 (siblings are +56; we avoid them).
need=$((workers + 1))
cpus=$(python3 - "$need" <<'PY'
import sys, time
need = int(sys.argv[1])
cores = list(range(0, 28))           # node-0 physical cores on this host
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
print(",".join(map(str, idle[:need])) if len(idle) >= need else "")
PY
)
[[ -n "$cpus" ]] || { echo "could not find $need idle cores on node 0" >&2; exit 1; }

run=$(mktemp -d "$work/reorder-lb.XXXXXX")
log="$run/run.log"
csv="$run/lb.csv"
pci=$(basename "$(readlink -f /sys/class/dlb2/dlb$device/device)")
{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Device: /dev/dlb$device, PCI $pci, Intel DLB 8.14.0"
    echo "CPUs (producer first, then workers): $cpus"
    echo "workers=$workers events=$events work_ns=$work_ns trials=$trials rates(keps)=$rates"
    (cd "$here" && sha256sum lb_bench.c lb_bench run_lb.sh)
    sha256sum "$library/libdlb.so"
    echo
} | tee "$log"

pos=0
one() {  # one BLOCK MODE RATE SLOW
    pos=$((pos + 1))
    echo "block $1 $2 rate=$3 slow=$4" | tee -a "$log"
    LD_LIBRARY_PATH="$library" timeout --kill-after=10s 180s "$bench" --mode "$2" --cpus "$cpus" \
        --workers "$workers" --events "$events" --trials "$trials" --work-ns "$work_ns" \
        --rate-keps "$3" --slow-mult "$4" --credits 1024 --block "$1" --position "$pos" \
        --csv "$csv" >> "$log" 2>&1 || { echo "FAILED block $1 $2 rate=$3 slow=$4" | tee -a "$log" >&2; exit 1; }
}

# Phase A: throughput (open loop)
for m in dlb mutex rr; do one 1 "$m" 0 1; done
# Phase B: latency vs load, balanced
for r in $rates; do for m in dlb mutex rr; do one 2 "$m" "$r" 1; done; done
# Phase C: latency vs load, one worker 4x slower
for r in $rates; do for m in dlb mutex rr; do one 3 "$m" "$r" 4; done; done

{
    echo
    echo "rows: $(($(grep -c . "$csv") - 1))"
    printf 'Free domains after: %s/%s\n' "$(cat /sys/class/dlb2/dlb$device/device/avail_resources/num_sched_domains)" "$(cat /sys/class/dlb2/dlb$device/device/total_resources/num_sched_domains)"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
