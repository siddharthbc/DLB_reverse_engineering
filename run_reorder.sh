#!/usr/bin/env bash
# Build reorder_bench on the course host and run one set of experiment 3/4 runs.
# Run this ON the DLB host (Artemisia), from the directory holding reorder_bench.c.
#
# Usage: run_reorder.sh SET WORK CPU [WINDOW_US]
#   SET        gaps | window | window-checks | window-sn
#   WORK       staging directory from the DLB setup record (holds library.path)
#   CPU        logical CPU to pin; pick an idle core on the device's NUMA node
#   WINDOW_US  gaps only: observation window in microseconds [20]
#
# gaps, window and window-checks never change device settings. window-sn expects
# sequence-number group 1 to have been reconfigured beforehand (see PLAN_REVIEW.md);
# it only reads the group and refuses to run if group 1 still matches group 0.
set -euo pipefail
umask 077

set_name=${1:?SET is required}
work=${2:?WORK is required}
cpu=${3:?CPU is required}
window_us=${4:-20}
device=0
trials=15

here=$(dirname -- "$(realpath -- "$0")")
library=$(cat "$work/library.path")
[[ -r "$library/libdlb.so" && -r "$library/dlb.h" ]] || { echo "libdlb not found in $library" >&2; exit 1; }
[[ -c /dev/dlb$device && -r /dev/dlb$device && -w /dev/dlb$device ]] ||
    { echo "/dev/dlb$device is not readable and writable by $(id -un)" >&2; exit 1; }

bench="$here/reorder_bench"
if [[ ! -x "$bench" || "$here/reorder_bench.c" -nt "$bench" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/reorder_bench.c" \
        -L"$library" -ldlb -pthread -o "$bench"
fi

busy() {  # percent busy over one second for the pinned CPU and its sibling(s)
    python3 - "$1" <<'PY'
import sys, time
cpus = [int(c) for c in sys.argv[1].split(',')]
def snap():
    out = {}
    for line in open('/proc/stat'):
        p = line.split()
        if p[0].startswith('cpu') and p[0][3:].isdigit() and int(p[0][3:]) in cpus:
            v = list(map(int, p[1:9]))
            out[int(p[0][3:])] = (sum(v), v[3] + v[4])
    return out
a = snap(); time.sleep(1); b = snap()
print(' '.join('cpu%d=%.0f%%' % (c, 100.0 * (1 - (b[c][1] - a[c][1]) / max(1, b[c][0] - a[c][0])))
               for c in sorted(b)))
PY
}

siblings=$(cat "/sys/devices/system/cpu/cpu$cpu/topology/thread_siblings_list")
node=$(basename "$(ls -d /sys/devices/system/cpu/cpu"$cpu"/node* | head -1)")
pci=$(basename "$(readlink -f /sys/class/dlb2/dlb$device/device)")
sns=/sys/class/dlb2/dlb$device/device/sequence_numbers
group0=$(cat "$sns/group0_sns_per_queue")
group1=$(cat "$sns/group1_sns_per_queue")

run=$(mktemp -d "$work/reorder-$set_name.XXXXXX")
log="$run/run.log"
{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device: /dev/dlb$device, PCI $pci (NUMA node $(cat "/sys/bus/pci/devices/$pci/numa_node")), Intel DLB 8.14.0"
    echo "Pinned logical CPU: $cpu, NUMA $node"
    echo "Logical CPUs on the same core: $siblings"
    echo "CPU use before the run: $(busy "$siblings")"
    echo "Sequence numbers per queue: group0=$group0 group1=$group1"
    (cd "$here" && sha256sum reorder_bench.c reorder_bench run_reorder.sh)
    sha256sum "$library/libdlb.so"
    echo
} | tee "$log"

position=0
run_one() {  # run_one BLOCK NAME [benchmark options...]
    local block=$1 name=$2
    shift 2
    position=$((position + 1))
    local stem="$run/$(printf 'b%d-p%03d-%s' "$block" "$position" "$name")"
    local -a cmd=("$bench" --device "$device" --cpu "$cpu" --trials "$trials"
                  --block "$block" --position "$position" "$@" --csv "$stem.events.csv")
    if [[ " $* " == *" --experiment window "* ]]; then
        cmd+=(--trials-csv "$stem.trials.csv")
    fi
    {
        echo "Block $block position $position"
        echo "./reorder_bench ${cmd[*]:1}" | sed "s#$run/##g"
    } >> "$log"
    if ! LD_LIBRARY_PATH="$library" timeout --kill-after=5s 120s "${cmd[@]}" >> "$log" 2>&1; then
        echo "FAILED at block $block position $position; see $log" | tee -a "$log" >&2
        exit 1
    fi
    echo >> "$log"
}

case "$set_name" in
gaps)
    # mode:first-gap. Block 2 repeats the conditions in reverse order.
    conditions=(ordered:0 unordered:0 ordered:4 unordered:4)
    for block in 1 2; do
        order=("${conditions[@]}")
        if [[ $block == 2 ]]; then
            order=(); for ((i=${#conditions[@]}-1; i>=0; i--)); do order+=("${conditions[i]}"); done
        fi
        for c in "${order[@]}"; do
            run_one "$block" "gaps-${c%%:*}-first${c##*:}" --experiment gaps \
                --mode "${c%%:*}" --first-gap "${c##*:}" --window-us "$window_us"
        done
    done
    ;;
window)
    # Offered events (including event 0) x mode:event0. Block 2 reverses both.
    sizes=(32 48 63 64 65 80 96)
    conditions=(ordered:hold unordered:hold ordered:immediate)
    for block in 1 2; do
        s_order=("${sizes[@]}"); c_order=("${conditions[@]}")
        if [[ $block == 2 ]]; then
            s_order=(); for ((i=${#sizes[@]}-1; i>=0; i--)); do s_order+=("${sizes[i]}"); done
            c_order=(); for ((i=${#conditions[@]}-1; i>=0; i--)); do c_order+=("${conditions[i]}"); done
        fi
        for n in "${s_order[@]}"; do
            for c in "${c_order[@]}"; do
                run_one "$block" "window-n$n-${c%%:*}-${c##*:}" --experiment window \
                    --mode "${c%%:*}" --event0 "${c##*:}" --total "$n" --stall-us 200
            done
        done
    done
    ;;
window-checks)
    # Ordered mode with event 0 held, near the plateau. One setting changes per
    # check relative to the main sweep (stall 200 us, 256 credits, CQ depth 8).
    sizes=(63 64 65 96)
    checks=("stall2000:--stall-us 2000" "stall20000:--stall-us 20000"
            "credits512:--credits 512" "cq16:--cq-depth 16")
    for block in 1 2; do
        s_order=("${sizes[@]}"); k_order=("${checks[@]}")
        if [[ $block == 2 ]]; then
            s_order=(); for ((i=${#sizes[@]}-1; i>=0; i--)); do s_order+=("${sizes[i]}"); done
            k_order=(); for ((i=${#checks[@]}-1; i>=0; i--)); do k_order+=("${checks[i]}"); done
        fi
        for k in "${k_order[@]}"; do
            read -r -a extra <<< "${k#*:}"
            for n in "${s_order[@]}"; do
                run_one "$block" "check-${k%%:*}-n$n" --experiment window --mode ordered \
                    --event0 hold --total "$n" "${extra[@]}"
            done
        done
    done
    ;;
window-sn)
    # Same held-event sweep on sequence-number group 1 after it was reconfigured.
    [[ "$group1" != "$group0" ]] ||
        { echo "group 1 still has $group1 sequence numbers per queue; nothing to compare" | tee -a "$log" >&2; exit 1; }
    sizes=($((group1 / 2)) $((group1 - 1)) "$group1" $((group1 + 1)) $((group1 + group1 / 4)))
    credits=$((group1 + group1 / 4 + 160))
    for block in 1 2; do
        s_order=("${sizes[@]}")
        if [[ $block == 2 ]]; then
            s_order=(); for ((i=${#sizes[@]}-1; i>=0; i--)); do s_order+=("${sizes[i]}"); done
        fi
        for n in "${s_order[@]}"; do
            run_one "$block" "sn$group1-n$n" --experiment window --mode ordered \
                --event0 hold --total "$n" --sn-group 1 --credits "$credits"
        done
    done
    ;;
*)
    echo "Unknown set: $set_name" >&2
    exit 2
    ;;
esac

# One events.csv (and trials.csv) per run directory, in run order.
merge() {  # merge SUFFIX OUTPUT
    local first=1 f
    for f in "$run"/b*-p*."$1".csv; do
        [[ -e "$f" ]] || continue
        if [[ $first == 1 ]]; then cat "$f" > "$run/$2"; first=0; else tail -n +2 "$f" >> "$run/$2"; fi
        rm -f -- "$f"
    done
}
merge events events.csv
merge trials trials.csv

{
    echo "CPU use after the run: $(busy "$siblings")"
    echo "Sequence numbers per queue after the run: group0=$(cat "$sns/group0_sns_per_queue") group1=$(cat "$sns/group1_sns_per_queue")"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
