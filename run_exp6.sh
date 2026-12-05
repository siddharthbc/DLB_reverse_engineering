#!/usr/bin/env bash
# Experiment 6: input-queue ceiling — how many events can sit in one queue?
# Run this ON the DLB host, from the directory holding queue_capacity.c.
# Usage: run_exp6.sh WORK [TRIALS] [CREDITS_LIST] [BOUND]
#
# For each queue type (ordered, directed) and each credit allocation, enqueue
# events with the consumer paused until a software credit refusal or occupancy
# mismatch, then drain and validate every event ID.  The last accepted count
# is the input-queue ceiling for that configuration.
#
# A smoke run:  run_exp6.sh $WORK 1 "128" 256
# The real run: run_exp6.sh $WORK 15 "128 256 512 1024 2048" 4096
set -euo pipefail
umask 077

work=${1:?WORK is required}
trials=${2:-15}
credits_list=${3:-"128 256 512 1024 2048"}
bound=${4:-4096}
step=1
device=0

here=$(dirname -- "$(realpath -- "$0")")
library=$(cat "$work/library.path")
[[ -r "$library/libdlb.so" && -r "$library/dlb.h" ]] || { echo "libdlb not found" >&2; exit 1; }
[[ -c /dev/dlb$device && -r /dev/dlb$device && -w /dev/dlb$device ]] ||
    { echo "/dev/dlb$device not accessible" >&2; exit 1; }

bench="$here/queue_capacity"
if [[ ! -x "$bench" || "$here/queue_capacity.c" -nt "$bench" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/queue_capacity.c" \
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

run=$(mktemp -d "$work/exp6.XXXXXX")
log="$run/run.log"
csv="$run/exp6.csv"
pci=$(basename "$(readlink -f /sys/class/dlb2/dlb$device/device)")
{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device: /dev/dlb$device, PCI $pci, Intel DLB 8.14.0"
    echo "CPU: $cpu   trials=$trials credits_list='$credits_list' bound=$bound step=$step"
    (cd "$here" && sha256sum queue_capacity.c queue_capacity run_exp6.sh)
    sha256sum "$library/libdlb.so"
    echo
} | tee "$log"

echo "block,trial,queue_type,credits,attempted,accepted,waiting_at_stop,drained,stop_reason" > "$csv"

run_one() {  # run_one BLOCK TRIAL QUEUE_TYPE CREDITS
    local block=$1 trial=$2 qtype=$3 cred=$4
    local this_bound=$bound
    [[ "$qtype" == "directed" ]] && this_bound=$((cred < bound ? cred + 1 : bound))
    echo "block=$block trial=$trial $qtype credits=$cred bound=$this_bound" | tee -a "$log"
    local out
    out=$(LD_LIBRARY_PATH="$library" timeout --kill-after=10s 30s "$bench" \
        "$qtype" "$device" "$cpu" "$cred" "$this_bound" "$step" 2>>"$log") || {
        echo "FAILED block=$block trial=$trial $qtype credits=$cred" | tee -a "$log" >&2
        return 1
    }
    local final
    final=$(echo "$out" | grep '^final,')
    if [[ -z "$final" ]]; then
        echo "No final line in output for block=$block trial=$trial $qtype credits=$cred" | tee -a "$log" >&2
        return 1
    fi
    # final format: final,credits,attempted,accepted,waiting_at_stop,drained,stop_reason
    IFS=',' read -r _ _ attempted accepted waiting drained stop_reason <<< "$final"
    echo "$block,$trial,$qtype,$cred,$attempted,$accepted,$waiting,$drained,$stop_reason" >> "$csv"
}

block=0

# Block 1: ordered first, then directed, forward credit order
block=$((block + 1))
for t in $(seq 0 $((trials - 1))); do
    for cred in $credits_list; do
        run_one $block "$t" ordered "$cred"
    done
    for cred in $credits_list; do
        run_one $block "$t" directed "$cred"
    done
done

# Block 2: reversed — directed first, then ordered, reverse credit order
block=$((block + 1))
rev_credits=$(echo "$credits_list" | tr ' ' '\n' | tac | tr '\n' ' ')
for t in $(seq 0 $((trials - 1))); do
    for cred in $rev_credits; do
        run_one $block "$t" directed "$cred"
    done
    for cred in $rev_credits; do
        run_one $block "$t" ordered "$cred"
    done
done

{
    echo
    echo "rows: $(($(wc -l < "$csv") - 1))"
    printf 'Free domains after: %s/%s\n' \
        "$(cat /sys/class/dlb2/dlb$device/device/avail_resources/num_sched_domains)" \
        "$(cat /sys/class/dlb2/dlb$device/device/total_resources/num_sched_domains)"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
