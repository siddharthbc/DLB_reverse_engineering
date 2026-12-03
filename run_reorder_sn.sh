#!/usr/bin/env bash
# Repeat the held-event sweep of experiment 4 while sequence-number group 1 is
# reconfigured and then restored. Run this ON the DLB host (Artemisia), from the
# directory holding reorder_bench.c.
#
# Usage: run_reorder_sn.sh WORK CPU [TARGET]
#   WORK    staging directory from the DLB setup record (holds library.path)
#   CPU     logical CPU to pin; pick an idle core on the device's NUMA node
#   TARGET  sequence numbers per queue for group 1 in phases 2 and 3 [128]
#
# THIS CHANGES A DEVICE-WIDE SETTING on /dev/dlb0 and puts it back:
#   1-before       group 1 as found     ordered queue on group 1
#                  (group 1 is set to TARGET)
#   2-changed      group 1 at TARGET    ordered queue on group 1
#   3-other-group  group 1 at TARGET    ordered queue on group 0
#                  (group 1 is set back)
#   4-restored     group 1 as found     ordered queue on group 1
# Every phase runs the same commands: ordered queue, event 0 held, 2 blocks of 15
# trials per size, with the size order reversed in block 2. Only the group and its
# setting differ.
#
# The script refuses to start if any scheduling domain exists on the device, and it
# sets group 1 back on every exit path after the change. It never deletes files:
# the per-run CSVs stay in each phase's parts/ folder next to the merged files.
set -euo pipefail
umask 077

work=${1:?WORK is required}
cpu=${2:?CPU is required}
target=${3:-128}
device=0
group=1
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

sysfs=/sys/class/dlb2/dlb$device/device
sn() { cat "$sysfs/sequence_numbers/group${1}_sns_per_queue"; }
free() { echo "$(cat "$sysfs/avail_resources/$1")/$(cat "$sysfs/total_resources/$1")"; }
state() {  # both settings, and how much of the device nobody is using
    echo "group0=$(sn 0) group1=$(sn 1) free_slots_group0=$(free num_sn0_slots)" \
         "free_slots_group1=$(free num_sn1_slots) free_domains=$(free num_sched_domains)"
}

original=$(sn "$group")
case "$target" in
64|128|256|512|1024) ;;
*) echo "TARGET must be 64, 128, 256, 512 or 1024" >&2; exit 2 ;;
esac
[[ "$target" != "$original" ]] ||
    { echo "group $group already has $target sequence numbers per queue; nothing to compare" >&2; exit 1; }
[[ "$(cat "$sysfs/avail_resources/num_sched_domains")" == "$(cat "$sysfs/total_resources/num_sched_domains")" ]] ||
    { echo "A scheduling domain exists on /dev/dlb$device ($(state)); not changing a device-wide setting" >&2; exit 1; }

# Offered events (including event 0): around the smaller setting and around the larger.
low=$((original < target ? original : target))
high=$((original < target ? target : original))
sizes=($((low - 1)) "$low" $((low + 1)) $((high - 1)) "$high" $((high + 1)) $((high + high / 4)))
credits=$((high + high / 4 + 160))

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

run=$(mktemp -d "$work/reorder-sn.XXXXXX")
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
    echo "Plan: group $group from $original to $target and back; offered sizes ${sizes[*]}; $credits credits"
    echo "Initial state: $(state)"
    (cd "$here" && sha256sum reorder_bench.c reorder_bench run_reorder_sn.sh)
    sha256sum "$library/libdlb.so"
    echo
} | tee "$log"

position=0
run_one() {  # run_one DIR BLOCK NAME [benchmark options...]
    local dir=$1 block=$2 name=$3
    shift 3
    position=$((position + 1))
    local stem="$dir/parts/$(printf 'b%d-p%03d-%s' "$block" "$position" "$name")"
    local -a cmd=("$bench" --device "$device" --cpu "$cpu" --trials "$trials"
                  --block "$block" --position "$position" "$@"
                  --csv "$stem.events.csv" --trials-csv "$stem.trials.csv")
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

merge() {  # merge DIR SUFFIX OUTPUT: join the per-run files in run order; parts are kept
    local first=1 f
    for f in "$1"/parts/b*-p*."$2".csv; do
        [[ -e "$f" ]] || continue
        if [[ $first == 1 ]]; then cat "$f" > "$1/$3"; first=0; else tail -n +2 "$f" >> "$1/$3"; fi
    done
}

phase() {  # phase NAME SN_GROUP: the held-event sweep in two blocks, the second reversed
    local name=$1 sn_group=$2 dir="$run/$1" block n i
    local -a order
    mkdir "$dir" "$dir/parts"
    echo "== Phase $name: ordered queue on group $sn_group; $(state)" | tee -a "$log"
    for block in 1 2; do
        order=("${sizes[@]}")
        if [[ $block == 2 ]]; then
            order=(); for ((i=${#sizes[@]}-1; i>=0; i--)); do order+=("${sizes[i]}"); done
        fi
        for n in "${order[@]}"; do
            run_one "$dir" "$block" "g$sn_group-n$n" --experiment window --mode ordered \
                --event0 hold --total "$n" --sn-group "$sn_group" --credits "$credits"
        done
    done
    merge "$dir" events events.csv
    merge "$dir" trials trials.csv
}

set_group() {  # set_group VALUE: change group 1 and confirm the new value through sysfs
    echo "== Setting group $group to $1 sequence numbers per queue; before: $(state)" | tee -a "$log"
    if ! LD_LIBRARY_PATH="$library" "$bench" --experiment set-sn --device "$device" \
            --sn-group "$group" --sequence-numbers "$1" >> "$log" 2>&1; then
        echo "set-sn failed; now: $(state)" | tee -a "$log" >&2
        return 1
    fi
    if [[ "$(sn "$group")" != "$1" ]]; then
        echo "sysfs does not show $1 for group $group; now: $(state)" | tee -a "$log" >&2
        return 1
    fi
    echo "== Group $group is set; now: $(state)" | tee -a "$log"
    echo >> "$log"
}

changed=0
restore() {  # runs on every exit; puts group 1 back if this script changed it
    local status=$? try
    trap - EXIT
    set +e
    if [[ $changed == 1 ]]; then
        echo "== Leaving early; restoring group $group to $original" | tee -a "$log" >&2
        for try in 1 2 3 4 5; do
            if set_group "$original"; then changed=0; break; fi
            sleep 1
        done
        [[ $changed == 0 ]] || echo "GROUP $group WAS NOT RESTORED: $(state)" | tee -a "$log" >&2
    fi
    exit "$status"
}
trap restore EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

phase 1-before "$group"
changed=1
set_group "$target"
phase 2-changed "$group"
phase 3-other-group 0
set_group "$original"
changed=0
phase 4-restored "$group"

{
    echo "CPU use after the run: $(busy "$siblings")"
    echo "Final state: $(state)"
    echo "Finished: $(date -Iseconds)"
} | tee -a "$log"
[[ "$(sn "$group")" == "$original" ]] || { echo "group $group is not back at $original" | tee -a "$log" >&2; exit 1; }
echo "RUN_DIR=$run"
