#!/bin/bash
# tess_level_copy (server/spirv_tesslevel.c): Mali-G720 r44p1's compiler faults (signal 11 at 0x0, libGLES_mali.so+0x20ff820)
# on a tessellation pipeline whose TCS reads its tess levels back, as vkd3d-proton and DXVK make every hull shader (a clamp:
# load, NClamp / NMax+NMin, store). Bright Memory: Infinite exits at level load on the Tab S10+ (DX12: the failed pipeline is
# 'out of video memory'); a G925 r49p1 builds the same pipelines. The bug is imitated beneath the SPIR-V fixes
# (VKBRIDGE_TEST_CRASH_PIPELINE=tesslevel: the crash guard faults at 0x0 on a TCS that reaches the driver reading its tess
# levels back), on tests/w3tess_check.c's tessellated draw with --tessread (tests/w3tess_tesc_read.spvasm).
#   1  copy off (VKBRIDGE_TESS_LEVEL_COPY=0), imitation on: the bug: the pipeline fails, 'CONTAINED driver crash'; the
#      fragment shader is not condemned (the pipeline has tessellation stages: 'not condemned', no bad-stages line)
#   2  copy on, imitation on, inline stages: drawn, no crash, 'tess_level_copy: ... made from a private copy' (4 loads)
#   3  the same with the stages made by vkCreateShaderModule (--modules): drawn, no crash
#   4  copy on, imitation on, the TCS without read-back (w3tess_tesc): drawn, the pass leaves it (no tess_level_copy line)
#   5  copy on, no imitation: drawn (the picture the same as without the pass: the same tess levels)
#   6  copy left to its default on this host GPU (not Arm's): off, no tess_level_copy line, and the imitation still faults
# Steps 1 and 6 with the tessellation stand-in off (VKBRIDGE_TESS_STANDIN=0: host/tessstandin_test.sh is its test): the bug as it was.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d "${TMPDIR:-/tmp}/tl.XXXXXX")
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-tl-$$.sock
log=$work/server.log
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_SPIRV_FIX -u VKBRIDGE_SHL_BARRIER -u VKBRIDGE_TESS_LEVEL_COPY -u VKBRIDGE_TEST_CRASH_PIPELINE \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= $srvenv \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# One run of w3tess_check (arguments before --) with <cache dir>/env = the switches after -- (the imitation, read from the
# server's own environment, goes there); $new: the server's log, $res the check's last line, $rc its exit status (0 drawn)
run() {
  local prog=("$out/w3tess_check") a
  while [ "$1" != -- ]; do prog+=("$1"); shift; done; shift
  srvenv=
  : > "$cache/env"
  echo VKBRIDGE_SPIRV_FIX=1 >> "$cache/env"
  for a in "$@"; do case $a in VKBRIDGE_TEST_CRASH_PIPELINE=*) srvenv=$a ;; *) echo "$a" >> "$cache/env" ;; esac; done
  rm -f "$cache/bad-stages" "$cache/stuck-pipelines"
  : > "$log"
  start
  VKB_W3TESS_FRAMES=${FRAMES:-3} timeout 120 "${prog[@]}" >$work/run.log 2>&1
  rc=$?
  res=$(tail -1 $work/run.log)
  kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
  new=$(cat "$log")
}
crashed() { echo "$new" | grep -q 'CONTAINED driver crash'; }
copied() { echo "$new" | grep -q "tess_level_copy: a tessellation control shader's read-back of its tess levels made from a private copy"; }
IMI=VKBRIDGE_TEST_CRASH_PIPELINE=tesslevel

# 1
run --tessread -- VKBRIDGE_TESS_LEVEL_COPY=0 VKBRIDGE_TESS_STANDIN=0 $IMI
if echo "$res" | grep -q "^SKIP"; then echo "$res"; exit 0; fi
[ $rc != 0 ] && crashed && echo "$new" | grep -q 'faulting at 0x0 on purpose (imitated Mali G720 r44p1 compiler) in a guarded call' &&
  echo "$new" | grep -q 'not condemned .*: the pipeline has tessellation stages' && ! grep -qs 'o=c' "$cache/bad-stages" && ! copied
step $? "copy off, imitation on: the bug: rc $rc ($res); $(echo "$new" | grep -o 'CONTAINED driver crash[^-]*' | head -1); FS not condemned"
# 2
run --tessread -- VKBRIDGE_TESS_LEVEL_COPY=1 $IMI
[ $rc = 0 ] && echo "$res" | grep -q '^DRAWN' && ! crashed && copied && echo "$new" | grep -q 'module 1 (app [0-9a-f]*), 4 load(s)'
step $? "copy on, imitation on, inline stages: $res; $(echo "$new" | grep -o 'tess_level_copy: .*module 1.*' | head -1 | cut -c1-60)..."
# 3
run --tessread --modules -- VKBRIDGE_TESS_LEVEL_COPY=1 $IMI
[ $rc = 0 ] && echo "$res" | grep -q '^DRAWN' && ! crashed && copied
step $? "copy on, imitation on, modules: $res"
# 4
run -- VKBRIDGE_TESS_LEVEL_COPY=1 $IMI
[ $rc = 0 ] && echo "$res" | grep -q '^DRAWN' && ! crashed && ! copied
step $? "copy on, the TCS without read-back: $res, left as it is"
# 5
run --tessread -- VKBRIDGE_TESS_LEVEL_COPY=1
[ $rc = 0 ] && echo "$res" | grep -q '^DRAWN' && copied
step $? "copy on, no imitation: $res"
# 6
run --tessread -- VKBRIDGE_TESS_STANDIN=0 $IMI
[ $rc != 0 ] && crashed && ! copied && ! echo "$new" | grep -q 'tess_level_copy on'
step $? "copy at its default on a GPU that is not Arm's: off (rc $rc, the imitation faults)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
