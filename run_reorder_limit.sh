#!/usr/bin/env bash
# Experiment 4 with the queue's scheduled-event limit set below its sequence-number
# count. Run this ON the DLB host (Artemisia), from the directory holding
# reorder_bench.c and libdlb-qid-inflight-limit.patch.
#
# Usage: run_reorder_limit.sh WORK CPU
#   WORK  staging directory from the DLB setup record (holds library.path)
#   CPU   logical CPU to pin; pick an idle core on the device's NUMA node
#
# Intel's libdlb always sets an ordered queue's scheduled-event limit equal to its
# sequence-number count, although the driver accepts any lower value. This script
# builds a private copy of libdlb with a small patch that reads the limit from
# DLB_TEST_QID_INFLIGHTS. It then runs the held-event sweep on a queue with the
# default sequence-number count and limits of 48, 32 and 16, plus the same library
# with the variable unset as a control.
#
# Nothing device-wide changes. The limit belongs to this benchmark's own queue and
# goes away with its scheduling domain. The installed libdlb is not modified. The
# script never deletes files: the private library and the per-run CSVs stay in the
# run directory.
set -euo pipefail
umask 077

work=${1:?WORK is required}
cpu=${2:?CPU is required}
device=0
trials=15
limits=(unset 48 32 16)
sizes=(15 16 17 31 32 33 47 48 49 63 64 65 96)

here=$(dirname -- "$(realpath -- "$0")")
library=$(cat "$work/library.path")
patch_file="$here/libdlb-qid-inflight-limit.patch"
[[ -r "$library/libdlb.so" && -r "$library/dlb.h" ]] || { echo "libdlb not found in $library" >&2; exit 1; }
[[ -r "$patch_file" ]] || { echo "$patch_file not found" >&2; exit 1; }
[[ -c /dev/dlb$device && -r /dev/dlb$device && -w /dev/dlb$device ]] ||
    { echo "/dev/dlb$device is not readable and writable by $(id -un)" >&2; exit 1; }

bench="$here/reorder_bench"
if [[ ! -x "$bench" || "$here/reorder_bench.c" -nt "$bench" ]]; then
    cc -O2 -std=c11 -Wall -Wextra -Werror -I"$library" "$here/reorder_bench.c" \
        -L"$library" -ldlb -pthread -o "$bench"
fi

sysfs=/sys/class/dlb2/dlb$device/device
sn() { cat "$sysfs/sequence_numbers/group${1}_sns_per_queue"; }
free() { echo "$(cat "$sysfs/avail_resources/$1")/$(cat "$sysfs/total_resources/$1")"; }
state() {
    echo "group0=$(sn 0) group1=$(sn 1) free_slots_group0=$(free num_sn0_slots)" \
         "free_slots_group1=$(free num_sn1_slots) free_domains=$(free num_sched_domains)"
}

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
pci=$(basename "$(readlink -f "$sysfs")")
default_sns=$(sn 0)

run=$(mktemp -d "$work/reorder-limit.XXXXXX")
log="$run/run.log"

# Private, patched copy of libdlb. Built the same way as the stock one ("make lib").
patched="$run/libdlb"
mkdir "$patched"
cp "$library"/*.c "$library"/*.h "$library/Makefile" "$library/version.map" "$patched/"
if ! { patch -d "$run" -p1 < "$patch_file" &&
        make -C "$patched" lib BASE_DIR="$(dirname "$library")"; } > "$run/library-build.log" 2>&1 ||
        [[ ! -r "$patched/libdlb.so" ]]; then
    echo "patched libdlb did not build; see $run/library-build.log" >&2
    exit 1
fi

{
    echo "Started: $(date -Iseconds)"
    echo "Host: $(hostname -f)"
    echo "Kernel: $(uname -r)"
    echo "Account: $(id -un)"
    echo "Device: /dev/dlb$device, PCI $pci (NUMA node $(cat "/sys/bus/pci/devices/$pci/numa_node")), Intel DLB 8.14.0"
    echo "Pinned logical CPU: $cpu, NUMA $node"
    echo "Logical CPUs on the same core: $siblings"
    echo "CPU use before the run: $(busy "$siblings")"
    echo "Plan: scheduled-event limits ${limits[*]} on a queue with $default_sns sequence numbers; offered sizes ${sizes[*]}"
    echo "Initial state: $(state)"
    (cd "$here" && sha256sum reorder_bench.c reorder_bench run_reorder_limit.sh libdlb-qid-inflight-limit.patch)
    echo "Stock library:"
    sha256sum "$library/dlb2_ioctl.c" "$library/libdlb.so"
    echo "Patched library (used for every run below):"
    sha256sum "$patched/dlb2_ioctl.c" "$patched/libdlb.so"
    echo
} | tee "$log"

position=0
run_one() {  # run_one LIMIT BLOCK TOTAL
    local limit=$1 block=$2 n=$3 dir="$run/limit-$1" expected
    position=$((position + 1))
    local stem="$dir/parts/$(printf 'b%d-p%03d-limit-%s-n%d' "$block" "$position" "$limit" "$n")"
    local -a cmd=("$bench" --device "$device" --cpu "$cpu" --trials "$trials"
                  --block "$block" --position "$position" --experiment window --mode ordered
                  --event0 hold --total "$n"
                  --csv "$stem.events.csv" --trials-csv "$stem.trials.csv")
    local -a setting=(-u DLB_TEST_QID_INFLIGHTS)
    local label="DLB_TEST_QID_INFLIGHTS unset:"
    expected=$default_sns
    if [[ $limit != unset ]]; then
        setting=("DLB_TEST_QID_INFLIGHTS=$limit")
        label="DLB_TEST_QID_INFLIGHTS=$limit"
        expected=$limit
    fi
    {
        echo "Block $block position $position"
        echo "$label ./reorder_bench ${cmd[*]:1}" | sed "s#$run/##g"
    } >> "$log"
    if ! env "${setting[@]}" LD_LIBRARY_PATH="$patched" timeout --kill-after=5s 120s "${cmd[@]}" \
            > "$stem.log" 2>&1; then
        cat "$stem.log" >> "$log"
        echo "FAILED at block $block position $position; see $log" | tee -a "$log" >&2
        exit 1
    fi
    cat "$stem.log" >> "$log"
    # The device must report the limit this run asked for.
    if ! grep -q " in_queue_inflight_limit=$expected " "$stem.log"; then
        echo "The device did not report a limit of $expected at position $position" | tee -a "$log" >&2
        exit 1
    fi
    echo >> "$log"
}

merge() {  # merge DIR SUFFIX OUTPUT: join the per-run files in run order; parts are kept
    local first=1 f
    for f in "$1"/parts/b*-p*."$2".csv; do
        [[ -e "$f" ]] || continue
        if [[ $first == 1 ]]; then cat "$f" > "$1/$3"; first=0; else tail -n +2 "$f" >> "$1/$3"; fi
    done
}

for limit in "${limits[@]}"; do mkdir "$run/limit-$limit" "$run/limit-$limit/parts"; done

# Block 2 reverses both the order of the limits and the order of the sizes.
for block in 1 2; do
    l_order=("${limits[@]}"); s_order=("${sizes[@]}")
    if [[ $block == 2 ]]; then
        l_order=(); for ((i=${#limits[@]}-1; i>=0; i--)); do l_order+=("${limits[i]}"); done
        s_order=(); for ((i=${#sizes[@]}-1; i>=0; i--)); do s_order+=("${sizes[i]}"); done
    fi
    for limit in "${l_order[@]}"; do
        for n in "${s_order[@]}"; do
            run_one "$limit" "$block" "$n"
        done
    done
done

for limit in "${limits[@]}"; do
    merge "$run/limit-$limit" events events.csv
    merge "$run/limit-$limit" trials trials.csv
done

{
    echo "CPU use after the run: $(busy "$siblings")"
    echo "Final state: $(state)"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
echo "RUN_DIR=$run"
