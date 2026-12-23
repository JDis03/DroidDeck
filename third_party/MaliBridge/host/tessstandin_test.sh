#!/bin/bash
# VKBRIDGE_TESS_STANDIN (server_guard.c tess_standin; default on, =0 off): Mali-G720 r44p1's compiler faults (signal 11 at 0x0,
# libGLES_mali.so+0x20ff820) on a D3D game's PN-triangle hull + domain shaders (vkd3d-proton and DXVK alike), and after such a
# contained crash every later tessellation pipeline hangs 10 s in that driver (non-tessellation ones still build): DX12 games exit
# on the failed PSO, DX11 ones stall until Unreal's 120 s render-thread watchdog. Now the first contained crash of a pipeline with
# tessellation stages is not retried: it and every later tessellation pipeline of the process get a tessellation-free stand-in
# at once (a stand-in VS that culls every vertex, the stand-in FS, triangle-list topology: the draws draw nothing), and no
# TCS/TES reaches the driver again; the stage sets are written to <cache>/tess-crashes, so the next run gives them the stand-in
# before any crash. The crash is imitated beneath the bridge (VKBRIDGE_TEST_CRASH_PIPELINE=tesslevel: a TCS that reads an
# output back faults at 0x0, as do marked pipelines). Data: tests/data/tess-pn (sets a = VS+TCS+TES, b and c with an FS).
#   1  on, imitation: a b c and a again: all VK_SUCCESS by the stand-in (4 lines), ONE contained crash and one imitated fault in
#      all (after it no TCS/TES reaches the driver: no wait, no retry), no strike toward poisoning; a plain pipeline after: built
#   2  off (=0): a and b fail -3 as before (crash, retry, crash each), no stand-in
#   3  on, a crashing pipeline without tessellation (marked): unchanged (-3), no stand-in
#   4  on, no imitation: a b c built by the driver, no stand-in, no crash
#   5  on, imitation, w3tess_check --tessread: the pipeline is the stand-in, the draw draws nothing (UNDRAWN), no device loss
#   6  off, the same draw: the old failure
#   7  the next run on step 7a's cache (a crashed: <cache>/tess-crashes): a gets the stand-in with no crash at all ('known')
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
data=${VKB_TESS_DATA:-$PWD/../tests/data/tess-pn}
work=$(mktemp -d "${TMPDIR:-/tmp}/tss.XXXXXX")
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-tss-$$.sock
log=$work/server.log
srv=
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# run <prog args...> -- <switches>: a fresh server and cache (switches in <cache>/env, the imitation in the server's environment)
run() {
  local prog=() a srvenv=
  while [ "$1" != -- ]; do prog+=("$1"); shift; done; shift
  [ -n "$KEEPCACHE" ] || { rm -rf "$cache"; mkdir -p "$cache"; }
  : > "$cache/env"
  for a in "$@"; do case $a in VKBRIDGE_TEST_CRASH_PIPELINE=*) srvenv=$a ;; *) echo "$a" >> "$cache/env" ;; esac; done
  : > "$log"
  rm -f "$sock"
  env -u VKBRIDGE_TESS_STANDIN -u VKBRIDGE_TESS_LEVEL_COPY -u VKBRIDGE_TEST_CRASH_PIPELINE -u VKBRIDGE_VS_STANDIN -u SteamAppId -u SteamGameId \
      VKBRIDGE_COMPILE_TIMEOUT_S=20 VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= $srvenv \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
  VKB_W3TESS_FRAMES=3 timeout 180 "${prog[@]}" >$work/run.log 2>&1
  rc=$?
  alive=0; kill -0 $srv 2>/dev/null && alive=1
  kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
  new=$(cat "$log")
  res=$(grep '^RESULT' $work/run.log | awk '{print $(NF)}' | tr '\n' ' ')
  last=$(tail -1 $work/run.log)
  standins=$(echo "$new" | grep -c 'tessellation stand-in:')
  contained=$(echo "$new" | grep -c 'CONTAINED driver crash')
  faults=$(echo "$new" | grep -c 'faulting at 0x0 on purpose')
  poisoned=$(echo "$new" | grep -c 'device poisoned')
  strikes=$(echo "$new" | grep -o '[0-9]* of 3 toward poisoning' | awk 'BEGIN {m = 0} $1 > m {m = $1} END {print m}')
  lost=$(echo "$new" | grep -ci 'device lost\|DEVICE_LOST')
}
summary() { echo "results [$res] rc=$rc standins=$standins contained=$contained faults=$faults poisoned=$poisoned max_strikes=$strikes lost=$lost alive=$alive"; }
IMI=VKBRIDGE_TEST_CRASH_PIPELINE=tesslevel
CHK=$out/tessstandin_check

# 1
run "$CHK" game "$data" a b c a -- $IMI
if grep -q '^SKIP' $work/run.log; then cat $work/run.log; exit 0; fi
[ "$res" = "0 0 0 0 0 " ] && [ "$standins" = 4 ] && [ "$poisoned" = 0 ] && [ "$strikes" = 0 ] && [ "$contained" = 1 ] && [ "$faults" = 1 ] &&
  [ "$alive" = 1 ] && ! echo "$new" | grep -q 'TIMED OUT'
step $? "on, imitation: three tess pipelines + a repeat VK_SUCCESS by the stand-in, one crash in all, no strike ($(summary))"
[ "$standins" -gt 0 ] && echo "$new" | grep 'tessellation stand-in:' | head -2 | cut -c1-420
# 2
run "$CHK" game "$data" a b -- $IMI VKBRIDGE_TESS_STANDIN=0
[ "$res" = "-3 -3 0 " ] && [ "$standins" = 0 ] && [ "$contained" = 4 ]
step $? "off: the old failure (-3), no stand-in ($(summary))"
# 3
run "$CHK" --marked plain -- $IMI
[ "$res" = "-3 0 " ] && [ "$standins" = 0 ]
step $? "on, a crashing pipeline without tessellation: unchanged (-3), no stand-in ($(summary))"
# 4
run "$CHK" game "$data" a b c --
[ "$res" = "0 0 0 0 " ] && [ "$standins" = 0 ] && [ "$contained" = 0 ]
step $? "on, no crash: the driver's own pipelines, no stand-in ($(summary))"
# 5
run "$out/w3tess_check" --tessread -- $IMI
[ $rc = 2 ] && echo "$last" | grep -q '^UNDRAWN' && [ "$standins" = 1 ] && [ "$lost" = 0 ] && [ "$alive" = 1 ]
step $? "on, imitation, a tessellated draw: the stand-in draws nothing: $last ($(summary))"
# 6
run "$out/w3tess_check" --tessread -- $IMI VKBRIDGE_TESS_STANDIN=0
[ $rc != 0 ] && [ $rc != 2 ] && [ "$standins" = 0 ]
step $? "off, the same draw: the old failure: $last ($(summary))"
# 7
run "$CHK" game "$data" a -- $IMI
k1=$(grep -c . "$cache/tess-crashes" 2>/dev/null)
KEEPCACHE=1 run "$CHK" game "$data" a -- $IMI
[ "${k1:-0}" -ge 1 ] && [ "$res" = "0 0 " ] && [ "$standins" = 1 ] && [ "$contained" = 0 ] && [ "$faults" = 0 ] && echo "$new" | grep -q 'tessellation stand-in: .*known'
step $? "the next run: the crashed stage set gets the stand-in before any crash (tess-crashes lines ${k1:-0}; $(summary))"

if [ $fails = 0 ]; then echo "OK: tessstandin $steps steps"; else echo "FAILED: tessstandin $fails of $steps steps"; exit 1; fi
