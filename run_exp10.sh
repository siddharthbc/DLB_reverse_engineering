#!/usr/bin/env bash
# Experiment 10: Real-application victim — cross-domain counter probe.
#
# Tests whether the 5a inflight_count channel works against realistic,
# time-varying DLB traffic (a feedback-controlled flowing pipeline) rather
# than the synthetic park-and-hold victim.
#
# Four workload profiles (web / batch / stream / ramp) create distinct
# occupancy patterns.  Three conditions:
#   leaky   observer reads the victim's queue (should classify above chance)
#   blind   observer reads an unallocated queue (attribution control)
#   padded  victim pads to constant occupancy (mitigation test)
#
# 30 trials per (profile, condition): two blocks of 15 with reversed
# condition order.  Total: 4 profiles × 3 conditions × 30 = 360 trials.
#
# Usage: run_exp10.sh WORK [TRIALS_PER_BLOCK] [DURATION_MS]
#   WORK              staging directory with library.path
#   TRIALS_PER_BLOCK  trials per block per (profile,condition), default 15
#   DURATION_MS       victim active pipeline duration, default 2000
set -euo pipefail
umask 077

work=${1:?WORK is required}
tpb=${2:-15}
dur_ms=${3:-2000}
device=0
blind_qid=20

here=$(dirname -- "$(realpath -- "$0")")
library=$(cat "$work/library.path")
[[ -r "$library/libdlb.so" && -r "$library/dlb.h" ]] || { echo "libdlb not found in $library" >&2; exit 1; }
[[ -c /dev/dlb$device && -r /dev/dlb$device && -w /dev/dlb$device ]] ||
    { echo "/dev/dlb$device not accessible" >&2; exit 1; }

# Compile both programs
victim_bin="$here/realistic_victim"
if [[ ! -x "$victim_bin" || "$here/realistic_victim.c" -nt "$victim_bin" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/realistic_victim.c" \
        -L"$library" -ldlb -pthread -lm -o "$victim_bin"
fi
observer_bin="$here/share_probe"
if [[ ! -x "$observer_bin" || "$here/share_probe.c" -nt "$observer_bin" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/share_probe.c" \
        -L"$library" -ldlb -pthread -o "$observer_bin"
fi

# Two quiet physical cores on NUMA node 0
read -r cpuV cpuO <<<"$(python3 - <<'PY'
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
[[ -n "$cpuV" && -n "$cpuO" ]] || { echo "could not pick two idle cores" >&2; exit 1; }

run=$(mktemp -d "$work/exp10.XXXXXX")
log="$run/run.log"
obs_dur=$((dur_ms + 1500))
pci=$(basename "$(readlink -f /sys/class/dlb2/dlb$device/device)")

# Generate shuffled job list: two blocks, reversed condition order
python3 - "$run/jobs.tsv" "$tpb" <<'PY'
import sys, random
out_path, tpb = sys.argv[1], int(sys.argv[2])
conditions = [(p, c) for p in range(4) for c in ('leaky', 'blind', 'padded')]
# Block 1
rng1 = random.Random(42)
b1 = [(c, p, t+1) for (p, c) in conditions for t in range(tpb)]
rng1.shuffle(b1)
# Block 2: reversed condition list, different shuffle
rng2 = random.Random(84)
rev = list(reversed(conditions))
b2 = [(c, p, t+tpb+1) for (p, c) in rev for t in range(tpb)]
rng2.shuffle(b2)
with open(out_path, 'w') as f:
    for cond, prof, trial in b1 + b2:
        f.write('%s\t%d\t%d\n' % (cond, prof, trial))
print(len(b1) + len(b2))
PY

njobs=$(grep -c . "$run/jobs.tsv")
{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device: /dev/dlb$device, PCI $pci, NUMA $(cat /sys/bus/pci/devices/$pci/numa_node)"
    echo "Victim CPU: $cpuV   Observer CPU: $cpuO"
    echo "trials_per_block=$tpb  duration_ms=$dur_ms  observer_ms=$obs_dur  blind_qid=$blind_qid"
    echo "Total jobs: $njobs"
    (cd "$here" && sha256sum realistic_victim.c realistic_victim share_probe.c share_probe run_exp10.sh)
    sha256sum "$library/libdlb.so"
    echo "SN before: group0=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group0_sns_per_queue) group1=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group1_sns_per_queue)"
    echo
} | tee "$log"

ok=0 fail=0 i=0
while IFS=$'\t' read -r cond prof trial; do
    i=$((i + 1))
    tag="$cond-p${prof}-t${trial}"
    info="$run/info-${tag}.tmp"
    poll="$run/exp10-${tag}.csv"
    rm -f "$info"

    pad_flag=""
    [[ "$cond" == padded ]] && pad_flag="--pad"

    LD_LIBRARY_PATH="$library" setsid nohup "$victim_bin" \
        --device "$device" --cpu "$cpuV" --profile "$prof" \
        --duration-ms "$dur_ms" --info "$info" $pad_flag \
        > "$run/victim-${tag}.log" 2>&1 &
    vpid=$!

    got=""
    for _ in $(seq 1 200); do [[ -s "$info" ]] && { got=1; break; }; sleep 0.02; done
    if [[ -z "$got" ]]; then
        echo "[$i/$njobs] $tag: victim wrote no info" | tee -a "$log"
        kill "$vpid" 2>/dev/null || true; wait "$vpid" 2>/dev/null || true
        fail=$((fail + 1))
        continue
    fi

    vqid=$(sed -n 's/^in_queue=//p' "$info")
    target=$vqid
    [[ "$cond" == blind ]] && target=$blind_qid

    if ! LD_LIBRARY_PATH="$library" "$observer_bin" \
        --role observer --device "$device" --cpu "$cpuO" \
        --target-qid "$target" --duration-ms "$obs_dur" --sample-us 200 \
        --poll-csv "$poll" > "$run/observer-${tag}.log" 2>&1; then
        echo "[$i/$njobs] $tag: observer failed" | tee -a "$log"
        fail=$((fail + 1))
    else
        ok=$((ok + 1))
    fi

    wait "$vpid" 2>/dev/null || true
    rm -f "$info"

    if (( i % 30 == 0 )); then
        echo "[$i/$njobs] ok=$ok fail=$fail (latest: $tag)" | tee -a "$log"
    fi
done < "$run/jobs.tsv"

{
    echo
    echo "=== Summary ==="
    echo "ran=$i ok=$ok fail=$fail"
    for cond in leaky blind padded; do
        cnt=$(ls "$run"/exp10-${cond}-*.csv 2>/dev/null | wc -l || echo 0)
        echo "  $cond: $cnt traces"
    done
    echo "SN after: group0=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group0_sns_per_queue) group1=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group1_sns_per_queue)"
    printf 'Free domains after: %s/%s\n' \
        "$(cat /sys/class/dlb2/dlb$device/device/avail_resources/num_sched_domains)" \
        "$(cat /sys/class/dlb2/dlb$device/device/total_resources/num_sched_domains)"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
