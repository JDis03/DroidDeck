#!/bin/bash
# The replay's cost of vkCmdPipelineBarrier2 (EXITRE, 2026-11-26): barrierpin_check bench records one SIMULTANEOUS_USE command buffer
# of N barriers (one memory, one buffer, one image barrier each) and times its vkEndCommandBuffer (VKBRIDGE_SYNC=1: the call waits
# for the server's replay), the driver's barrier a no-op (VKBRIDGE_TEST_NOOP_BARRIER2=1) so the time is the bridge's own.
# Arms "name|outdir|ENV=v ENV2=v" (outdir: a host/out of the build to run; empty = $VKB_OUT or ./out), run in turn ROUNDS times
# (ABAB..., a server per run); prints each run's median and, per arm, the median of its runs.
#   ./barrierbench.sh "base-off|/x/out|VKBRIDGE_BARRIER_PIN=0" "base-on|/x/out|VKBRIDGE_BARRIER_PIN=1" "new||"
# N (default 10000), REPS (default 30), ROUNDS (default 5) from the environment.
cd "$(dirname "$0")"
N=${N:-10000} REPS=${REPS:-30} ROUNDS=${ROUNDS:-5}
work=$(mktemp -d); srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -rf "${work:?}"' EXIT
declare -A res
for round in $(seq "$ROUNDS"); do
  for arm in "$@"; do
    IFS='|' read -r name dir envs <<<"$arm"
    out=${dir:-${VKB_OUT:-$PWD/out}}
    sock=$work/$name.sock; rm -f "$sock"
    # shellcheck disable=SC2086
    env VKBRIDGE_PROBE=0 VKBRIDGE_TEST_NOOP_BARRIER2=1 $envs VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
        "$out/vkbridge-server" --socket "$sock" --log "$work/$name.$round.log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
    srv=$!
    for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
    line=$(VKBRIDGE_SYNC=1 VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/barrierpin_check" bench "$N" "$REPS" 2>&1 | grep -m1 '^BENCH\|^FAILED\|^SKIP')
    kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
    grep -q 'NOOP_BARRIER2' "$work/$name.$round.log" || line="$line (no no-op driver barrier in the log!)"
    m=$(sed -nE 's/.*median ([0-9.]+).*/\1/p' <<<"$line")
    res[$name]="${res[$name]} $m"
    echo "round $round $name: $line"
  done
done
for arm in "$@"; do
  name=${arm%%|*}
  med=$(tr ' ' '\n' <<<"${res[$name]}" | grep . | sort -g | awk '{a[NR]=$1} END {print a[int((NR+1)/2)]}')
  echo "ARM $name median-of-medians ${med} us per vkEndCommandBuffer of $N barriers (runs:${res[$name]})"
done
