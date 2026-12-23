#!/bin/bash
# Pipeline-cache hits answered on the calling thread (RUNNERCOST option 2). Since the compile runners every pipeline create waits for
# two cross-thread wakes plus a copy (244 us a create on the S10+ RE5 device, test67; the driver's own time 0.39 ms: mostly cache hits).
# A hit does not compile, so it needs no runner: the guard asks the driver first on the calling thread with
# VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT (pipelineCreationCacheControl, turned on at vkCreateDevice where the driver
# has it) and hands the create to a runner only on VK_PIPELINE_COMPILE_REQUIRED. A driver that works on a flagged call anyway (two
# flagged calls past 20 ms), or never answers one from its cache (64 tries), gets the try turned off for that device.
# Imitations (lavapipe answers every flagged create with COMPILE_REQUIRED): VKBRIDGE_TEST_PCC_HIT=1 the try's call goes to the
# driver without the flag and counts as a hit; =slow the same, 25 ms long (a driver compiling despite the flag).
# Each run a server of its own, crash_contain_check --many 40 (the same plain pipeline 40 times):
#   1 the device turned the feature on; every create was tried on the calling thread or the try went off for a reason it names;
#     all 40 built
#   2 =1: 40 of 40 answered on the calling thread, no create handed to a runner (no 'compile runners: N pipeline call' line), all built
#   3 =slow: the try goes off after two slow calls ("works on them"), the rest (38) go to the runners, all built
#   4 runners off (VKBRIDGE_COMPILE_RUNNERS=0): no try at all (the calling thread compiles anyway), all built
#   5 VKBRIDGE_PCC_TRY=0: no try, the runners take all 40 as before
#   7 VKBRIDGE_PCC_TRY unset (t87: ships off; steps 1-4 and 6 set it to 1): the same as 5, and the feature not turned on
# Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
fails=0
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pcchit-$$.sock
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
boot() {
  local log=$1; shift
  rm -f "$sock"
  env "$@" VKBRIDGE_PROBE=0 VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c-$(basename "$log" .log)" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
client() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/crash_contain_check" "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
# hits line: "device N: cache hits on the calling thread: H of T flagged tries answered there ..."
hits() { sed -n 's/.*cache hits on the calling thread: \([0-9]*\) of \([0-9]*\) flagged tr.*/\1 \2/p' "$1" | head -1; }
runners() { sed -n 's/.*compile runners: \([0-9]*\) pipeline call.*/\1/p' "$1" | head -1; }
built() { grep -o '^MANY 40 [0-9.]* ms ([0-9]* built)' "$1" | sed -n 's/.*(\([0-9]*\) built)/\1/p'; }

L=$work/plain.log
boot "$L" VKBRIDGE_PCC_TRY=1
client --many 40 >"$work/t1.log" 2>&1
stop
on=$(grep -c 'vkCreateDevice: pipelineCreationCacheControl on' "$L")
read -r h t <<<"$(hits "$L")"; r=$(runners "$L"); b=$(built "$work/t1.log")
off=$(grep -m1 -o 'cache hits on the calling thread off on device [0-9]*: [^(]*' "$L")
[ "$on" -ge 1 ] && [ "$t" = 40 ] && [ "${b:-0}" = 40 ] && [ $(( ${h:-0} + ${r:-0} )) = 40 ]
step $? "1 feature on ($on), ${h:-?} of ${t:-?} answered on the calling thread, ${r:-0} to runners, ${b:-?} built${off:+; $off}"
h1=${h:-0}

L=$work/hit.log
boot "$L" VKBRIDGE_PCC_TRY=1 VKBRIDGE_TEST_PCC_HIT=1
client --many 40 >"$work/t2.log" 2>&1
stop
read -r h t <<<"$(hits "$L")"; r=$(runners "$L"); b=$(built "$work/t2.log")
[ "$h" = 40 ] && [ "$t" = 40 ] && [ -z "$r" ] && [ "${b:-0}" = 40 ]
step $? "2 imitated hits: ${h:-?} of ${t:-?} answered on the calling thread, runners ${r:-none}, ${b:-?} built"

L=$work/slow.log
boot "$L" VKBRIDGE_PCC_TRY=1 VKBRIDGE_TEST_PCC_HIT=slow
client --many 40 >"$work/t3.log" 2>&1
stop
read -r h t <<<"$(hits "$L")"; r=$(runners "$L"); b=$(built "$work/t3.log")
off=$(grep -c 'cache hits on the calling thread off on device [0-9]*: 2 flagged calls took over 20 ms' "$L")
[ "$off" = 1 ] && [ "$t" = 2 ] && [ "${r:-0}" = 38 ] && [ "${b:-0}" = 40 ]
step $? "3 a driver working on flagged calls: off=$off after ${t:-?} tries, ${r:-?} to runners, ${b:-?} built"

L=$work/norun.log
boot "$L" VKBRIDGE_PCC_TRY=1 VKBRIDGE_COMPILE_RUNNERS=0 VKBRIDGE_TEST_PCC_HIT=1
client --many 40 >"$work/t4.log" 2>&1
stop
read -r h t <<<"$(hits "$L")"; b=$(built "$work/t4.log")
[ -z "$t" ] && [ "${b:-0}" = 40 ]
step $? "4 runners off: tries ${t:-none}, ${b:-?} built"

L=$work/notry.log
boot "$L" VKBRIDGE_PCC_TRY=0 VKBRIDGE_TEST_PCC_HIT=1
client --many 40 >"$work/t5.log" 2>&1
stop
read -r h t <<<"$(hits "$L")"; r=$(runners "$L"); b=$(built "$work/t5.log")
[ -z "$t" ] && [ "${r:-0}" = 40 ] && [ "${b:-0}" = 40 ]
step $? "5 VKBRIDGE_PCC_TRY=0: tries ${t:-none}, ${r:-?} to runners, ${b:-?} built"

# 6 a driver that never answers a flagged create from its cache (lavapipe: step 1 had 0 hits): off after
#   VKBRIDGE_PCC_NOHIT_TRIES (256 by default; 20 here), the rest to the runners
if [ "$h1" = 0 ]; then
  L=$work/nohit.log
  boot "$L" VKBRIDGE_PCC_TRY=1 VKBRIDGE_PCC_NOHIT_TRIES=20
  client --many 40 >"$work/t6.log" 2>&1
  stop
  read -r h t <<<"$(hits "$L")"; r=$(runners "$L"); b=$(built "$work/t6.log")
  off=$(grep -c 'cache hits on the calling thread off on device [0-9]*: 20 flagged tries, none answered from the cache' "$L")
  [ "$off" = 1 ] && [ "$t" = 20 ] && [ "${r:-0}" = 40 ] && [ "${b:-0}" = 40 ]
  step $? "6 never a hit: off=$off after ${t:-?} tries, ${r:-?} to runners, ${b:-?} built"
else
  echo "  skip 6 (the driver answered $h1 flagged creates from its cache)"
fi

# 7 (t87: the try ships off) VKBRIDGE_PCC_TRY unset: the feature is not turned on, no try, the runners take all 40 as before
L=$work/unset.log
boot "$L" VKBRIDGE_TEST_PCC_HIT=1
client --many 40 >"$work/t7.log" 2>&1
stop
read -r h t <<<"$(hits "$L")"; r=$(runners "$L"); b=$(built "$work/t7.log")
on=$(grep -c 'vkCreateDevice: pipelineCreationCacheControl on' "$L")
[ "$on" = 0 ] && [ -z "$t" ] && [ "${r:-0}" = 40 ] && [ "${b:-0}" = 40 ]
step $? "7 VKBRIDGE_PCC_TRY unset (ships off): feature on lines $on, tries ${t:-none}, ${r:-?} to runners, ${b:-?} built"

if [ $fails = 0 ]; then echo "OK: all steps"; else echo "FAILED: $fails steps"; exit 1; fi
