#!/bin/bash
# low-memory step 3 (2026-11-22): VKBRIDGE_DESC_GROW=1 - vkd3d-proton's descriptor heap sets made as big as they are written.
# RE Village's start on the Mali-G720 (low-memory step 2 D1): 40 heap sets of 1,000,000 = 1198 MB of the driver's GPU pages in 3 s,
# the step before the 8 GB launch kill; cut to 262,144 (D2) the pages were 319 MB but the picture went black (writes dropped).
# Here sets no pipeline layout names (vkd3d's CPU-only heaps) start small and grow as written; nothing is dropped; a bound set
# is whole. tests/descgrow_check makes vkd3d's heaps (CPU-only, shader-visible, and one made before its pipeline layout),
# writes, copies, null-fills and binds as vkd3d does and reads every descriptor back through a dispatch.
#   (FAKE = VKBRIDGE_FAKE_MISSING=desclimits,robustness2 (Mali's limits and its null-descriptor stand-ins) + VKBRIDGE_FAKE_DESCGPU=16)
#   1  FAKE, switch off: every read right, no grow line; the driver pages of the big sets = G1
#   2  FAKE, VKBRIDGE_DESC_GROW=1: every read right; install line; CPU heap sets made at 16384 and grown (to 524288 for the 300,000
#      write), the late heap grown whole at its bind, the destroyed small heap forgotten; end line; big-set pages G2 <= G1 - 40 MB
#   3  VKBRIDGE_DESC_GROW=1 on lavapipe as it is (robustness2 nulls reach the driver): every read right, sets grown
#   4  VKBRIDGE_DESC_GROW=0: no grow line, every read right
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkb-dgrow-$$.sock
srv=
stop() { [ -n "$srv" ] && kill -9 $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
trap 'exit 143' TERM INT HUP
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_FAKE_DRIVER -u VKBRIDGE_FAKE_DESCHEAP -u VKBRIDGE_FAKE_DESCGPU -u VKBRIDGE_DESC_LIMIT \
      -u VKBRIDGE_DESC_BUDGET_MB -u VKBRIDGE_DESC_LINES -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_DESC_CUT -u VKBRIDGE_DESC_GROW "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  cl=$d/client.out
}
check() { timeout 300 "$out/descgrow_check" >$cl 2>&1; }
reads() { # number of PASS read lines, and the OK line
  local p; p=$(grep -c "^PASS index\|^PASS late heap" $cl); grep -q "^OK:" $cl && echo "$p" || echo "0($p)"; }
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
gpu() { grep -m1 -o "the driver's GPU pages grew [0-9-]* MB" "$log" | grep -o "[0-9-]*" | head -1; }
FAKE="VKBRIDGE_FAKE_MISSING=desclimits,robustness2 VKBRIDGE_FAKE_DESCGPU=16"

# 1
start off $FAKE
check; rc=$?; sleep 0.5; stop
r1=$(reads); g1=$(gpu); n1=$(grep -c "VKBRIDGE_DESC_GROW" "$log")
[ $rc = 0 ] && [ "$r1" -ge 6 ] && [ "$n1" = 0 ] && [ -n "$g1" ]
step $? "switch off: check rc $rc, reads $r1, grow lines $n1, big-set GPU pages ${g1:-?} MB"

# 2
start on $FAKE VKBRIDGE_DESC_GROW=1
check; rc=$?; sleep 0.5; stop
r2=$(reads); g2=$(gpu)
inst=$(grep -c "descriptor heap sets grown on demand (VKBRIDGE_DESC_GROW)" "$log")
g524=$(grep -c "grown from [0-9]* to 524288 descriptors of 1000000 (written past its size)" "$log")
gbind=$(grep -c "grown from 16384 to 1000000 descriptors of 1000000 (bound)" "$log")
end=$(grep -m1 -o "[0-9]* made small, [0-9]* whole from the start.*" "$log")
made=$(echo "$end" | sed -E 's/^([0-9]+) made small.*/\1/'); whole=$(echo "$end" | sed -E 's/.* made small, ([0-9]+) whole.*/\1/')
[ $rc = 0 ] && [ "$r2" -ge 6 ] && [ "$inst" -ge 1 ] && [ "$g524" -ge 3 ] && [ "$gbind" -ge 3 ] && [ "${made:-0}" -ge 9 ] && [ "${whole:-0}" -ge 3 ] \
  && [ -n "$g2" ] && [ -n "$g1" ] && [ "$g2" -le $((g1-40)) ]
step $? "VKBRIDGE_DESC_GROW=1: check rc $rc, reads $r2, install $inst, grown to 524288 x$g524, whole at bind x$gbind, end '$end', GPU pages ${g2:-?} MB vs ${g1:-?}"

# 3
start plain VKBRIDGE_DESC_GROW=1
check; rc=$?; sleep 0.5; stop
r3=$(reads); n3=$(grep -c "grown from" "$log")
[ $rc = 0 ] && [ "$r3" -ge 6 ] && [ "$n3" -ge 6 ]
step $? "VKBRIDGE_DESC_GROW=1 on lavapipe's own nulls: check rc $rc, reads $r3, growths $n3"

# 4
start zero $FAKE VKBRIDGE_DESC_GROW=0
check; rc=$?; sleep 0.5; stop
r4=$(reads); n4=$(grep -c "VKBRIDGE_DESC_GROW" "$log")
[ $rc = 0 ] && [ "$r4" -ge 6 ] && [ "$n4" = 0 ]
step $? "VKBRIDGE_DESC_GROW=0: check rc $rc, reads $r4, grow lines $n4"

[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps"
[ $fails = 0 ]
