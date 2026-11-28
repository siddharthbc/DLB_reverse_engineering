[CmdletBinding()]
param(
    [ValidatePattern('^[a-zA-Z0-9._-]+$')]
    [string]$UnityId = 'sbanaka',

    [ValidateRange(-1, 4095)]
    [int]$Device = -1
)

$ErrorActionPreference = 'Stop'
$logDirectory = Join-Path $PSScriptRoot 'smoke_results'
New-Item -ItemType Directory -Path $logDirectory -Force | Out-Null
$runId = (Get-Date).ToUniversalTime().ToString('yyyyMMddTHHmmssZ')
$runId += '-' + [Guid]::NewGuid().ToString('N').Substring(0, 8)
$logPath = Join-Path $logDirectory "$runId.log"
$statusPath = Join-Path $logDirectory "$runId.status"

$probe = [Convert]::ToBase64String([IO.File]::ReadAllBytes(
    (Join-Path $PSScriptRoot 'check_hardware.py')))
$benchmark = [Convert]::ToBase64String([IO.File]::ReadAllBytes(
    (Join-Path $PSScriptRoot 'order_bench.c')))
$remoteScript = @'
set -euo pipefail
printf 'DLB hardware inventory\n'
printf '%s' '__PROBE__' | base64 -d | python3 -

selected=__DEVICE__
nodes=()
ids=()
for candidate in /dev/dlb[0-9]*; do
    if [[ ${candidate##*/} =~ ^dlb([0-9]+)$ ]]; then
        id=${BASH_REMATCH[1]}
        if [[ -c "$candidate/dlb" ]]; then
            candidate="$candidate/dlb"
        fi
        if [[ -c "$candidate" && -r "$candidate" && -w "$candidate" ]]; then
            if [[ "$selected" == -1 || "$selected" == "$id" ]]; then
                nodes+=("$candidate")
                ids+=("$id")
            fi
        fi
    fi
done
if [[ ${#ids[@]} == 0 ]]; then
    printf 'BLOCKED: no matching DLB device node with read and write permissions.\n' >&2
    exit 20
fi
if [[ ${#ids[@]} != 1 ]]; then
    printf 'BLOCKED: multiple DLB nodes are accessible. Specify the course-assigned device number.\n' >&2
    printf 'Candidate: %s\n' "${nodes[@]}" >&2
    exit 21
fi
printf 'Selected DLB node: %s\n' "${nodes[0]}"

if ! command -v cc >/dev/null || ! command -v timeout >/dev/null; then
    printf 'BLOCKED: the host needs cc and timeout.\n' >&2
    exit 22
fi
scratch=$(mktemp -d)
trap 'rm -f -- "$scratch/order_bench.c" "$scratch/order_bench" "$scratch/smoke.csv"; rmdir -- "$scratch"' EXIT
cd "$scratch"
printf '%s' '__BENCHMARK__' | base64 -d > order_bench.c
if ! cc -O2 -std=c11 -Wall -Wextra -Werror order_bench.c -ldlb -pthread -o order_bench; then
    printf 'BLOCKED: compilation failed. Check the installed libdlb header and library.\n' >&2
    exit 23
fi

rc=0
timeout --kill-after=5s 20s ./order_bench --device "${ids[0]}" --mode both \
    --batch 4 --trials 1 --csv smoke.csv || rc=$?
if [[ -f smoke.csv ]]; then
    printf 'DLB_CSV_BEGIN\n'
    cat smoke.csv
    printf 'DLB_CSV_END\n'
fi
exit "$rc"
'@
$remoteScript = $remoteScript.Replace('__PROBE__', $probe).
    Replace('__BENCHMARK__', $benchmark).Replace('__DEVICE__', [string]$Device)

Write-Host "Connecting to $UnityId@artemisia.ece.ncsu.edu."
Write-Host 'Enter your course password in this terminal if prompted.'
Write-Host "Results will be saved in $logPath."

$ErrorActionPreference = 'Continue'
$remoteScript | & ssh.exe -T -o BatchMode=no -o ConnectTimeout=10 `
    -o ConnectionAttempts=1 -o NumberOfPasswordPrompts=1 `
    -o StrictHostKeyChecking=yes -o ServerAliveInterval=15 -o ServerAliveCountMax=2 `
    "$UnityId@artemisia.ece.ncsu.edu" "tr -d '\r' | bash -s" 2>&1 |
    ForEach-Object { "$_" } | Tee-Object -FilePath $logPath
$sshExitCode = $LASTEXITCODE
Set-Content -LiteralPath $statusPath -Value $sshExitCode -Encoding ASCII

if ($sshExitCode -eq 0) {
    Write-Host 'Smoke test finished. Check the result log for both modes.'
} else {
    Write-Host "Smoke test stopped with exit code $sshExitCode. See the result log."
}
exit $sshExitCode
