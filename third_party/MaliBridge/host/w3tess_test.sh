#!/bin/bash
# VKBRIDGE_SKIP_SHADERS on a tessellated draw made the way vkd3d-proton makes The Witcher 3's terrain on a Mali-G925 tablet
# (tests/w3tess_check.c: every stage inline in its pipeline stage (maintenance5), TCS/TES in dxil-spirv's shape with loose
# per-vertex built-ins, a patch list, an indexed draw). The server runs as on the G925: an emulation on (BC, so the emulation layer
# sits in the pipeline path and the GPU profiler beneath the SPIR-V fixes, as there), the SPIR-V fixes on (the per-vertex fold of
# TCS/TES) and shl_barrier on (the TCS has a constant left shift), VKBRIDGE_GPU_PROF=2 + VKBRIDGE_HANG_DETECT=1 as in arms.
#   1  no skip: the draw is drawn; the profiler names the pipeline 'topo 10' with its four stages (the names the next steps use);
#   2  SKIP_SHADERS=h-<the profiler's TCS name>: the draw is dropped, 'HANG bisect: draw with h-<tcs> dropped'
# (15:51 and 16:49: two device runs printed 'drops ... 2 listed shader(s)' and never dropped; before the fix the
#      profiler hashed the rewritten code plainly and the hang layer by the fold's output, two names for one stage);
#   3  the same with the profiler's TES name;
#   4  SKIP_SHADERS=tess: every pipeline with a tessellation stage dropped, whatever its names ('HANG bisect: draw with tess dropped');
#   5  the stages made with vkCreateShaderModule (--modules), SKIP_SHADERS=h-<the profiler's TCS name>: dropped;
#   6  an unrelated name: drawn, nothing dropped, the entry counted; a malformed entry is said to be unused;
#   7  the SPIR-V fixes off (no fold, no shl_barrier; the emulation layer kept so the profiler sees pipelines): its names still drop the draw;
#   8  the halving bisect (bits:<n>:<hex>): of bits:1:0 and bits:1:1 exactly one drops the pipeline, its line names the pipeline's
#      key and all four stages; bits:32:<the key's low 32 bits> drops it, the other value at 32 bits does not; cbits (compute
#      only) leaves the draw alone; a malformed bits entry is said to be unused.
#   9  VKBRIDGE_TESS_FORCE_ONE=1: drawn, 'HANG diag: TESS_FORCE_ONE h-<tcs> (inline) tess levels capped at 1: 2 level store(s)', the
# profiler's TCS name unchanged (Witcher 3 fps 11-22: splitting The Witcher 3's 9.6 ms terrain pass);
#  10  the same with modules;
#  11  VKBRIDGE_TRIVIAL_FS=tess: the centre is the constant shader's 0.5 (CONSTANT, rc 3), 'HANG diag: TRIVIAL_FS h-<fs> (inline) made constant';
#  12  modules: TRIVIAL_FS=tess and =h-<fs> both constant; an unrelated name draws as before, a malformed entry is said; both switches.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-w3tess-$$.sock
log=$work/server.log
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_HANG_DETECT -u VKBRIDGE_SKIP_SHADERS -u VKBRIDGE_TESS_FORCE_ONE -u VKBRIDGE_TRIVIAL_FS -u VKBRIDGE_GPU_PROF -u VKBRIDGE_SPIRV_FIX -u VKBRIDGE_SHL_BARRIER \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# One run of w3tess_check with <cache dir>/env = the device's switches + the arguments after --; $new: its log lines, $res its
# last output line, $rc its exit status (0 drawn, 2 dropped)
G925="VKBRIDGE_FAKE_MISSING=bc VKBRIDGE_SPIRV_FIX=1 VKBRIDGE_SHL_BARRIER=1"
ARMS="VKBRIDGE_GPU_PROF=2 VKBRIDGE_HANG_DETECT=1 VKBRIDGE_TEST_GPROF_S=0.3"
run() {
  local prog=("$out/w3tess_check")
  while [ "$1" != -- ]; do prog+=("$1"); shift; done; shift
  printf '%s\n' $base $ARMS "$@" > "$cache/env"
  # a server per run, stopped before its log is read: its info lines are written out at exit at the latest
  : > "$log"
  start
  VKB_W3TESS_FRAMES=${FRAMES:-1500} timeout 120 "${prog[@]}" >$work/run.log 2>&1
  rc=$?
  res=$(tail -1 $work/run.log)
  kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
  new=$(cat "$log")
}
# The profiler's line for the tessellated pipeline: '... 0x1:<vs> 0x2:<tcs> 0x4:<tes> 0x10:<fs> | topo 10 ...'
prof_line() { echo "$new" | grep 'worst .* | topo 10 ' | tail -1; }
stage_name() { prof_line | grep -o " 0x$1:[0-9a-f]\{16\}" | head -1 | cut -d: -f2; }
dropped() { echo "$new" | grep -q "HANG bisect: draw with $1 dropped"; }

base=$G925
# 1
run --
if echo "$res" | grep -q "^SKIP"; then echo "$res"; exit 0; fi
tcs=$(stage_name 2) tes=$(stage_name 4) vs=$(stage_name 1)
[ $rc = 0 ] && echo "$res" | grep -q '^DRAWN' && [ -n "$tcs" ] && [ -n "$tes" ] && [ -n "$vs" ] &&
  echo "$new" | grep -q 'per-vertex built-ins of geometry/tessellation shaders folded' && echo "$new" | grep -q 'shl_barrier: optimization barriers'
step $? "no skip: drawn ($res); the profiler: $(prof_line | grep -o 'prims/workgroups: .*' | cut -c19-)"
# 2
run -- VKBRIDGE_SKIP_SHADERS=h-$tcs
[ $rc = 2 ] && dropped "h-$tcs" && echo "$new" | grep -q "hang bisect drops draws and dispatches using 1 listed shader"
step $? "SKIP_SHADERS=h-$tcs (the profiler's TCS): $res; $(echo "$new" | grep -o 'HANG bisect: .*' | head -1)"
# 3
run -- VKBRIDGE_SKIP_SHADERS=h-$tes
[ $rc = 2 ] && dropped "h-$tes"
step $? "SKIP_SHADERS=h-$tes (the profiler's TES): $res"
# 4
run -- VKBRIDGE_SKIP_SHADERS=tess
[ $rc = 2 ] && dropped tess && echo "$new" | grep -q "using 0 listed shader(s) and every draw of a pipeline with a tessellation stage (tess)"
step $? "SKIP_SHADERS=tess: $res; $(echo "$new" | grep -o 'HANG bisect: .*' | head -1)"
# 5
run --modules -- VKBRIDGE_SKIP_SHADERS=h-$tcs
[ $rc = 2 ] && dropped "h-$tcs"
step $? "stages as modules, SKIP_SHADERS=h-$tcs: $res"
# 6
run -- "VKBRIDGE_SKIP_SHADERS=h-0123456789abcdef,h-zz"
[ $rc = 0 ] && ! echo "$new" | grep -q 'HANG bisect:' && echo "$new" | grep -q "using 1 listed shader" &&
  echo "$new" | grep -q "VKBRIDGE_SKIP_SHADERS entry 'h-zz' not used"
step $? "an unrelated name: $res, nothing dropped; a malformed entry said to be unused"
# 7
base="VKBRIDGE_FAKE_MISSING=bc VKBRIDGE_SPIRV_FIX=0 VKBRIDGE_SHL_BARRIER=0"
run --
if echo "$res" | grep -q "^SKIP"; then echo "$res"; exit 0; fi
tcs7=$(stage_name 2)
run -- VKBRIDGE_SKIP_SHADERS=h-$tcs7
[ -n "$tcs7" ] && [ $rc = 2 ] && dropped "h-$tcs7"
step $? "the SPIR-V fixes off: SKIP_SHADERS=h-$tcs7 (the profiler's TCS there): $res"

# 8
base=$G925
run -- VKBRIDGE_SKIP_SHADERS=bits:1:0
r0=$rc n0=$new
run -- VKBRIDGE_SKIP_SHADERS=bits:1:1
r1=$rc n1=$new
both="$n0
$n1"
bline=$(echo "$both" | grep -o 'HANG bisect: draw with bits:1:[01] dropped (pipeline .*' | head -1)
key=$(echo "$bline" | grep -o 'key [0-9a-f]\{16\}' | cut -c5-)
low=${key:8:8} other=$(printf '%08x' $(( 0x${key:8:8} ^ 1 )))
ok=1
{ [ $r0 = 2 ] && [ $r1 = 0 ]; } || { [ $r0 = 0 ] && [ $r1 = 2 ]; } || ok=0
echo "$bline" | grep -q "0x1=h-$vs 0x2=h-$tcs 0x4=h-$tes 0x10=h-" || ok=0
echo "$n0" | grep -q "every graphics or compute pipeline whose key ends in bits:1:0 (1/2 of them)" || ok=0
run -- VKBRIDGE_SKIP_SHADERS=bits:32:$low
[ $rc = 2 ] && echo "$new" | grep -q "HANG bisect: draw with bits:32:$((16#$low)) dropped\|HANG bisect: draw with bits:32:$(printf %x $((16#$low))) dropped" || ok=0
run -- VKBRIDGE_SKIP_SHADERS=bits:32:$other
[ $rc = 0 ] || ok=0
run -- VKBRIDGE_SKIP_SHADERS=cbits:1:0,cbits:1:1
[ $rc = 0 ] || ok=0
run -- VKBRIDGE_SKIP_SHADERS=bits:3:9
[ $rc = 0 ] && echo "$new" | grep -q "entry 'bits:3:9' not used" || ok=0
[ $ok = 1 ]
step $? "halving bisect: bits:1:0 rc $r0, bits:1:1 rc $r1 (exactly one dropped); key $key; bits:32 by the key drops, the other value not; cbits leaves draws; bad entry said"

# 9-12: the terrain-split test switches (Witcher 3 fps 11-22): VKBRIDGE_TESS_FORCE_ONE caps the TCS levels at 1, VKBRIDGE_TRIVIAL_FS
# makes fragment shaders constant; the rewritten stages keep their names
fs=$(stage_name 10)
diag() { echo "$new" | grep -o "HANG diag: $1 h-[0-9a-f]* ([^)]*) [^:]*: [0-9]* [a-z(]*" | head -1; }
# 9
base=$G925
run -- VKBRIDGE_TESS_FORCE_ONE=1
d9=$(diag TESS_FORCE_ONE)
[ $rc = 0 ] && grep -q "TESS_FORCE_ONE h-$tcs (inline) tess levels capped at 1: 2 level" <<<"$d9" &&
  echo "$new" | grep -q "levels capped at 1 (VKBRIDGE_TESS_FORCE_ONE)" && [ "$(stage_name 2)" = "$tcs" ]
step $? "TESS_FORCE_ONE=1 (inline): $res; '$d9'; profiler TCS name kept $(stage_name 2)"
# 10
run --modules -- VKBRIDGE_TESS_FORCE_ONE=1
d10=$(diag TESS_FORCE_ONE)
[ $rc = 0 ] && grep -q "TESS_FORCE_ONE h-$tcs (module) tess levels capped at 1: 2 level" <<<"$d10"
step $? "TESS_FORCE_ONE=1 (modules): $res; '$d10'"
# 11
run -- VKBRIDGE_TRIVIAL_FS=tess
d11=$(diag TRIVIAL_FS)
[ $rc = 3 ] && grep -q "TRIVIAL_FS h-$fs (inline) made constant: 1 output" <<<"$d11"
step $? "TRIVIAL_FS=tess (inline): $res; '$d11'"
# 12
run --modules -- VKBRIDGE_TRIVIAL_FS=tess
r12a=$rc d12a=$(diag TRIVIAL_FS)
run --modules -- VKBRIDGE_TRIVIAL_FS=h-$fs
r12b=$rc d12b=$(diag TRIVIAL_FS)
run -- "VKBRIDGE_TRIVIAL_FS=h-0123456789abcdef,h-zz"
r12c=$rc n12c=$new
run -- VKBRIDGE_TRIVIAL_FS=tess VKBRIDGE_TESS_FORCE_ONE=1 VKBRIDGE_SKIP_SHADERS=h-0123456789abcdef
r12d=$rc
[ $r12a = 3 ] && grep -q "(module in a tessellated pipeline) made constant" <<<"$d12a" && [ $r12b = 3 ] && grep -q "TRIVIAL_FS h-$fs (module) made constant" <<<"$d12b" &&
  [ $r12c = 0 ] && ! echo "$n12c" | grep -q 'HANG diag: TRIVIAL_FS' && echo "$n12c" | grep -q "VKBRIDGE_TRIVIAL_FS entry 'h-zz' not used" && [ $r12d = 3 ]
step $? "TRIVIAL_FS modules: tess rc $r12a, by name rc $r12b (want 3 3); unrelated name rc $r12c (want 0), bad entry said; both switches rc $r12d (want 3)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
