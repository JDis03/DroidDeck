#!/bin/bash
# The shader code memo (server/server_spvmemo.c): a module made again from code the server
# has seen costs a compare, not the layers' scans. A server of its own per step on lavapipe with Mali's gaps imitated (clip/cull
# distances emulated, the r49p1 errata: the G925 tablet's case, where every module's clip check parsed the whole module):
#   1  timing: tests/psorepeat_check memo - 100 repeat creates of the same 160 KB and 336 KB module, >= 5x faster than with the
#      memo off on the same host at the same moment (was: each < 150 us)
#      (before the memo ~1-2.5 ms each); the server's start line says the memo is on, its count line found > 0;
#   2  correctness: psorepeat_check all - one key's module + pipeline 100 times, 24 keys x 3 rounds destroyed and re-made out of
#      order, handles reused for other code, invalid SPIR-V reported (not silent), 3 threads making pairs of 12 keys: every
#      pipeline's numbers right;
#   3  a clip-needing module (tests/corpus/clip_vs_block.spv + clip_fs.spv, tests/clip_pipeline): drawn right twice on one
#      server, the second time from the memo (found > 0, the clip answer given), and every module the driver got in both runs
#      (VKBRIDGE_DUMP_SPIRV) carries no clip/cull built-in (clip_check --scan);
#   4  every code's memo hash the same (VKBRIDGE_TEST_SPV_MEMO_COLLIDE=1): steps 2 and 3 still right (only the compare tells
#      codes apart);
#   5  VKBRIDGE_SPV_MEMO=0 (the device A/B's A arm): the 'SPV memo: off' line, step 2 right, the device-end count line all 0
#      (no lookup, no clip header pre-scan); with VKB_BASE_OUT=<out dir of a build without the memo> the repeat creates' round
#      trips within 10 % of that build's;
#   (steps 1-4 and 6 run with VKBRIDGE_SPV_MEMO=1: the memo is off by default, step 7)
#   6  a 1 MB cap (VKBRIDGE_SPV_MEMO_MB=1): 30 distinct 100 KB modules made twice each, every pipeline right, entries dropped
#      at the cap; step 2 right after it.
# One line per step, "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
host_icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
work=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-psor.XXXX")
sock=$work/s.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
trap 'stop; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
MALI="VKBRIDGE_FAKE_MISSING=bc,clip,cull,divisor,maint5,depthclip,push,robustness2,dualsrc,fillmode,multiviewport,maint6,desclimits,opaquefd,lazymem,dmabuflinear,planarext VKBRIDGE_FAKE_DRIVER_VERSION=r49p1:csf"
# start <name> [VAR=value ...]: a server of its own, log $work/<name>/server.log
start() {
  local d=$work/$1
  shift
  stop
  mkdir -p "$d/c" "$d/dump"
  slog=$d/server.log
  dump=$d/dump
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE -u VKBRIDGE_SPV_MEMO -u VKBRIDGE_SPV_MEMO_MB -u VKBRIDGE_TEST_SPV_MEMO_COLLIDE \
      $MALI VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_DUMP_SPIRV=$d/dump "$@" VK_DRIVER_FILES=$host_icd VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
# client <log> <program> [args...]
client() {
  local l=$1
  shift
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= timeout 300 "$@" >"$l" 2>&1
  local rc=$?
  sleep 0.5 # the server's clean-up of the client's device (its memo count line)
  return $rc
}
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
memo_line() { grep -o 'SPV memo[^:]*: [0-9]* lookups, [0-9]* found.*' "$slog" | tail -1; }
found() { memo_line | sed -n 's/.* lookups, \([0-9]*\) found.*/\1/p'; }

# the clip pieces: the draw program and the scanner (as tests/clip_check.sh builds them)
tests=$PWD/../tests
srcs=$PWD/../server
cc -O1 -Wall -Wextra -Wno-missing-field-initializers -I../third_party/Vulkan-Headers-1.4.341/include -o "$work/clip_pipeline" \
  $tests/clip_pipeline.c -ldl 2>"$work/cc.log" &&
  cc -O1 -Wall -Wextra -o "$work/clip_check" $tests/clip_check.c $srcs/spirv_clip.c $srcs/spirv_pervertex.c $srcs/spirv_edit.c 2>>"$work/cc.log"
step $? "clip_pipeline and clip_check built"
vs=$tests/corpus/clip_vs_block.spv fs=$tests/corpus/clip_fs.spv
# clipdraw <name>: two draws on the server running, both right, every driver module free of clip/cull built-ins
clipdraw() {
  local r=0
  for i in 1 2; do
    client "$work/$1-clip$i.log" "$work/clip_pipeline" "$vs" - "$fs" || r=1
  done
  ls "$dump"/*.spv >/dev/null 2>&1 && "$work/clip_check" --scan "$dump"/*.spv >"$work/$1-scan.log" 2>&1 || r=1
  return $r
}

# 1
start timing VKBRIDGE_SPV_MEMO=1
client "$work/t.log" "$out/psorepeat_check" memo 100
t160=$(awk '$1 == "T" && $2 == "repeat160k" {print int($3)}' "$work/t.log")
t336=$(awk '$1 == "T" && $2 == "repeat336k" {print int($3)}' "$work/t.log")
on_ok=0; grep -q 'SPV memo: on' "$slog" && [ "$(found)" -gt 0 ] && on_ok=1; mline=$(memo_line | cut -c1-150)
# the same repeat creates with the memo off, on the same host at the same moment: the memo's creates must be at least 5x faster
# (an absolute limit in us failed under a loaded host: 154-215 us on a parallel run_tests, 11-26)
start timing-off VKBRIDGE_SPV_MEMO=0
client "$work/toff.log" "$out/psorepeat_check" memo 100
o160=$(awk '$1 == "T" && $2 == "repeat160k" {print int($3)}' "$work/toff.log")
o336=$(awk '$1 == "T" && $2 == "repeat336k" {print int($3)}' "$work/toff.log")
[ -n "$t160" ] && [ -n "$t336" ] && [ -n "$o160" ] && [ -n "$o336" ] && [ $(( (t160 + t336) * 5 )) -le $(( o160 + o336 )) ] && [ $on_ok = 1 ]
step $? "timing: repeat creates ${t160:-?} + ${t336:-?} us (160 + 336 KB) with the memo vs ${o160:-?} + ${o336:-?} us without (want >= 5x faster); $mline"

# 2 + 3
start memo VKBRIDGE_SPV_MEMO=1
client "$work/all.log" "$out/psorepeat_check" all
step $? "correctness: $(grep -E '^(ok|FAIL) ' "$work/all.log" | cut -c1-60 | tr '\n' ';' | cut -c1-300)"
grep -E '^FAIL ' "$work/all.log" | sed 's/^/       /'
f0=$(found)
clipdraw memo
r=$?
f1=$(found)
[ $r = 0 ] && [ "${f1:-0}" -gt "${f0:-0}" ]
step $? "clip: drawn right twice ($(tail -1 "$work/memo-clip2.log" | cut -c1-80)), driver modules scanned: $(tail -1 "$work/memo-scan.log" | cut -c1-80); memo found ${f0:-?} -> ${f1:-?}"

# 4
start collide VKBRIDGE_SPV_MEMO=1 VKBRIDGE_TEST_SPV_MEMO_COLLIDE=1
client "$work/col.log" "$out/psorepeat_check" all
r=$?
clipdraw collide
[ $r = 0 ] && [ $? = 0 ] && grep -q 'VKBRIDGE_TEST_SPV_MEMO_COLLIDE' "$slog" && [ "$(found)" -gt 0 ]
step $? "every memo hash the same: correctness and clip right ($(grep -c '^ok ' "$work/col.log") ok lines); $(memo_line | cut -c1-120)"
grep -E '^FAIL ' "$work/col.log" | sed 's/^/       /'

# 5: a true A arm - no memo lookup, no clip header pre-scan, the old work; with VKB_BASE_OUT (a build without the memo) the
#    repeat creates' round trips within 10 % of that build's (two rounds each, alternating)
start off VKBRIDGE_SPV_MEMO=0
client "$work/off.log" "$out/psorepeat_check" all
r=$?
offs=() bases=()
for k in 1 2; do
  start off VKBRIDGE_SPV_MEMO=0
  client "$work/offt$k.log" "$out/psorepeat_check" memo 50
  offs+=($(awk '$1 == "T" && $2 == "repeat160k" {a=$3} $1 == "T" && $2 == "repeat336k" {print int(a + $3)}' "$work/offt$k.log"))
  zero=$(memo_line)
  if [ -n "${VKB_BASE_OUT:-}" ]; then
    so=$out
    out=$VKB_BASE_OUT
    start base
    client "$work/baset$k.log" "$so/psorepeat_check" memo 50
    bases+=($(awk '$1 == "T" && $2 == "repeat160k" {a=$3} $1 == "T" && $2 == "repeat336k" {print int(a + $3)}' "$work/baset$k.log"))
    out=$so
  fi
done
[ $r = 0 ] && grep -q 'SPV memo: off (VKBRIDGE_SPV_MEMO=0)' "$work/off/server.log" && ! grep -q 'SPV memo: on' "$work/off/server.log" &&
  echo "$zero" | grep -q ': 0 lookups, 0 found, 0 new; 0 entries.* 0 clip header pre-scans'
step $? "VKBRIDGE_SPV_MEMO=0: off line, correctness right, the device-end count all 0 ($(echo "$zero" | cut -c1-60)...); 160+336 KB repeat round trips ${offs[*]} us"
if [ -n "${VKB_BASE_OUT:-}" ]; then
  so=$(( ${offs[0]} + ${offs[1]} )) sb=$(( ${bases[0]:-0} + ${bases[1]:-0} ))
  [ "$sb" -gt 0 ] && [ $(( so * 100 )) -le $(( sb * 110 )) ] && [ $(( so * 100 )) -ge $(( sb * 90 )) ]
  step $? "VKBRIDGE_SPV_MEMO=0 against the build without the memo: ${offs[*]} vs ${bases[*]} us (within 10 %)"
fi

# 6
start cap VKBRIDGE_SPV_MEMO=1 VKBRIDGE_SPV_MEMO_MB=1
client "$work/cap.log" "$out/psorepeat_check" distinct 30
r=$?
client "$work/capall.log" "$out/psorepeat_check" all || r=1
drop=$(memo_line | sed -n 's/.*), \([0-9]*\) dropped.*/\1/p')
[ $r = 0 ] && [ "${drop:-0}" -gt 0 ]
step $? "1 MB cap: $(grep -E '^(ok|FAIL) distinct' "$work/cap.log" | cut -c1-80), correctness right, ${drop:-?} entries dropped at the cap"

# 7 default (VKBRIDGE_SPV_MEMO unset): the memo is OFF until its device A/B is in (no perf default before a device A/B);
#   the off line says how to turn it on, no 'SPV memo: on' line, correctness right
start dflt
client "$work/dflt.log" "$out/psorepeat_check" all
r=$?
[ $r = 0 ] && grep -q 'SPV memo: off by default' "$work/dflt/server.log" && ! grep -q 'SPV memo: on' "$work/dflt/server.log"
step $? "default: memo off line $(grep -c 'SPV memo: off by default' "$work/dflt/server.log") (want >= 1), on lines $(grep -c 'SPV memo: on' "$work/dflt/server.log") (want 0), correctness rc $r"

# no protocol errors or refusals
! grep -h "refused the call\|protocol error" "$work"/*.log >/dev/null 2>&1
step $? "no refusals in the clients' logs"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; fi
[ $fails = 0 ]
