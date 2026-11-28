#!/usr/bin/env bash
# Leakage demonstration on the 5a counter-read channel. A victim obliviously runs one
# of four ordered-queue workload "classes" (the secret); an observer in a SEPARATE
# domain records the victim's queue occupancy over time. Three conditions:
#   leaky    observer reads the victim's queue; the victim's occupancy varies by class
#   blind    observer reads an UNALLOCATED queue (attribution control; no victim signal)
#   padded   observer reads the victim's queue, but the victim pads occupancy to a
#            constant for every class (mitigation)
# Offline, classify_leak.py tries to recover the class from each occupancy trace.
#
# Run this ON the DLB host, from the directory holding share_probe.c.
# Usage: run_leak.sh WORK [TRIALS_PER_CLASS] [SLOTS] [PLATEAU_MS]
# Neither process changes a device-wide setting; the observer only reads counters.
set -euo pipefail
umask 077

work=${1:?WORK is required}
trials=${2:-20}
slots=${3:-6}
pms=${4:-90}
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

run=$(mktemp -d "$work/reorder-leak.XXXXXX")
mkdir "$run/infos"
log="$run/run.log"
dur=$(( slots * (pms + 35) + 250 ))
blind_qid=1
pci=$(basename "$(readlink -f /sys/class/dlb2/dlb$device/device)")

# One shuffled job list: 3 conditions x 4 classes x TRIALS, interleaved in time.
python3 - "$run/jobs.tsv" "$trials" "$slots" <<'PY'
import sys, random
out, trials, slots = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
rng = random.Random(1234)
def sched(cls):
    if cls == 0:                       # light: low, flat
        xs = [rng.randint(4, 12) for _ in range(slots)]
    elif cls == 1:                     # heavy: high, flat
        xs = [rng.randint(48, 62) for _ in range(slots)]
    elif cls == 2:                     # bursty: alternating low/high
        xs = [rng.randint(4, 10) if i % 2 == 0 else rng.randint(50, 62) for i in range(slots)]
    else:                              # ramp: increasing
        xs = [min(64, max(1, 8 + (52 * i) // (slots - 1) + rng.randint(-3, 3))) for i in range(slots)]
    return xs
jobs = []
for cond in ("leaky", "blind", "padded"):
    for cls in range(4):
        for t in range(1, trials + 1):
            s = [60] * slots if cond == "padded" else sched(cls)
            jobs.append((cond, cls, t, ",".join(map(str, s))))
rng.shuffle(jobs)
with open(out, "w") as f:
    for cond, cls, t, s in jobs:
        f.write("%s\t%d\t%d\t%s\n" % (cond, cls, t, s))
print(len(jobs))
PY

{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device: /dev/dlb$device, PCI $pci, Intel DLB 8.14.0"
    echo "Victim CPU: $cpuV   Observer CPU: $cpuO"
    echo "classes=4 trials/class=$trials slots=$slots plateau_ms=$pms observer_poll_ms=$dur"
    (cd "$here" && sha256sum share_probe.c share_probe run_leak.sh)
    sha256sum "$library/libdlb.so"
    echo
} | tee "$log"

njobs=$(grep -c . "$run/jobs.tsv")
i=0
while IFS=$'\t' read -r cond cls trial sched; do
    i=$((i + 1))
    info="$run/infos/$cond-c$cls-t$trial.info"
    LD_LIBRARY_PATH="$library" setsid nohup "$bench" --role driver --device "$device" --cpu "$cpuV" \
        --schedule "$sched" --plateau-ms "$pms" --info "$info" > /dev/null 2>&1 &
    vpid=$!
    got=""
    for _ in $(seq 1 100); do [[ -s "$info" ]] && { got=1; break; }; sleep 0.02; done
    if [[ -z "$got" ]]; then echo "job $i ($cond c$cls t$trial): victim wrote no info" | tee -a "$log"; kill "$vpid" 2>/dev/null || true; continue; fi
    vqid=$(sed -n 's/^in_queue=//p' "$info")
    target=$vqid
    [[ "$cond" == blind ]] && target=$blind_qid
    if ! LD_LIBRARY_PATH="$library" "$bench" --role observer --device "$device" --cpu "$cpuO" \
        --target-qid "$target" --duration-ms "$dur" --sample-us 200 \
        --poll-csv "$run/leak-$cond-c$cls-t$trial.csv" > /dev/null 2>&1; then
        echo "job $i ($cond c$cls t$trial): observer failed" | tee -a "$log"
    fi
    wait "$vpid" 2>/dev/null || true
done < "$run/jobs.tsv"

{
    echo "ran $i of $njobs jobs"
    echo "Sequence numbers after: group0=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group0_sns_per_queue) group1=$(cat /sys/class/dlb2/dlb$device/device/sequence_numbers/group1_sns_per_queue)"
    printf 'Free domains after: %s/%s\n' "$(cat /sys/class/dlb2/dlb$device/device/avail_resources/num_sched_domains)" "$(cat /sys/class/dlb2/dlb$device/device/total_resources/num_sched_domains)"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
