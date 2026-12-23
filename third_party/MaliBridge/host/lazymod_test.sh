#!/bin/bash
# Shader module code kept once and the driver's module made only while a pipeline is made (server_codestore.c,
# server_lazymod.c): what pipelines compute stays right. A server of its own per step, tests/lazymod_check.c
# (distinct-constant compute shaders: a pipeline built from another module's code writes other numbers):
#   1  the desktop driver as it is: values, modules destroyed before their pipeline runs, one code in three pipelines,
#      specialization constants, a stage's inline module (maintenance5), shader module identifiers and a pipeline
#      made from an identifier after its module went (SKIP where the driver has no VK_EXT_shader_module_identifier:
#      lavapipe; VKB_HOST_ICD=<RADV's manifest> runs them);
#   2  the Mali profile (clip/cull distance emulation keeps the modules' code; maintenance5 hidden);
#   3  the Mali profile with the code store's hash forced to one value for every code (VKBRIDGE_TEST_CODE_HASH=1): a
#      hash match is never taken for the same code without comparing all of it;
#   4  VKBRIDGE_LAZY_MODULES=0 VKBRIDGE_SHARED_CODE=0 (the old behaviour): the same results, the identifier
#      pipeline's result the same as in 1;
#   5  the compile guard's stuck-spirv dump (a compile that spins past VKBRIDGE_COMPILE_WARN_S=1): every file written
#      is byte for byte one of the shaders the program gave (no Mali profile here: its clip emulation demotes them).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-lazymod-$$.sock
srv=
MALI=bc,clip,cull,divisor,maint5,depthclip,push,robustness2,dualsrc,fillmode,multiviewport,maint6,desclimits,opaquefd,lazymem,dmabuflinear,planarext
MALI_HIDE=VK_KHR_maintenance5,VK_KHR_push_descriptor,VK_EXT_robustness2,VK_KHR_robustness2,VK_EXT_vertex_attribute_divisor,VK_KHR_vertex_attribute_divisor,VK_EXT_depth_clip_enable,VK_KHR_maintenance6
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_LAZY_MODULES -u VKBRIDGE_SHARED_CODE "$@" VKBRIDGE_PROBE=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
summary() { grep -E '^(ok|FAIL|SKIP) ' "$1" | cut -d' ' -f1,2 | tr '\n' ' '; }
# check <name> <mali 0/1> [server env...]: runs lazymod_check; $rc, $out_f
check() {
  local name=$1 mali=$2
  shift 2
  start "$name" "$@"
  out_f=$work/$name.out
  if [ "$mali" = 1 ]; then
    VKBRIDGE_HIDE_EXTS=$MALI_HIDE VKBRIDGE_MAX_API=1.3 timeout 120 "$out/lazymod_check" --n 48 >"$out_f" 2>&1
  else
    timeout 120 "$out/lazymod_check" --n 48 >"$out_f" 2>&1
  fi
  rc=$?
  stop
}

# 1
check plain 0
ident1=$(grep -o '^identpipe result [-0-9]*' "$out_f")
[ $rc = 0 ] && grep -q '^ok values' "$out_f"
step $? "1 desktop driver: $(summary "$out_f")(${ident1:-no identifier pipeline}; $(tail -1 "$out_f"))"

# 2
check mali 1 VKBRIDGE_FAKE_MISSING=$MALI
[ $rc = 0 ] && grep -q '^ok values' "$out_f" && grep -q '^ok spec' "$out_f"
step $? "2 Mali profile: $(summary "$out_f")($(tail -1 "$out_f"))"

# 3
check collide 1 VKBRIDGE_FAKE_MISSING=$MALI VKBRIDGE_TEST_CODE_HASH=1
[ $rc = 0 ] && grep -q '^ok values' "$out_f" && grep -q '^ok destroyed' "$out_f"
step $? "3 Mali profile, every code's hash forced equal: $(summary "$out_f")($(tail -1 "$out_f"))"

# 4
check old 0 VKBRIDGE_LAZY_MODULES=0 VKBRIDGE_SHARED_CODE=0
ident4=$(grep -o '^identpipe result [-0-9]*' "$out_f")
[ $rc = 0 ] && grep -q '^ok values' "$out_f" && [ "$ident4" = "$ident1" ]
step $? "4 VKBRIDGE_LAZY_MODULES=0 VKBRIDGE_SHARED_CODE=0: $(summary "$out_f")(${ident4:-no identifier pipeline} vs ${ident1:-none}; $(tail -1 "$out_f"))"

# 5
d=$work/spin
mkdir -p "$d/c" "$d/known"
"$out/lazymod_check" --dump-known "$d/known"
rm -f "$sock"
# without the run's Mali profile (run_tests.sh): its clip emulation hands the guard the demoted vertex code, by design
env -u LD_PRELOAD -u VKB_PROFILE_FAKE_MISSING -u VKB_PROFILE_HIDE_EXTS -u VKB_PROFILE_FAKE_API -u VKBRIDGE_FAKE_MISSING \
  VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_COMPILE_WARN_S=1 VKBRIDGE_COMPILE_TIMEOUT_S=3 VKBRIDGE_PROBE=0 \
  VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
  "$out/vkbridge-server" --socket "$sock" --log "$d/server.log" --cache-dir "$d/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
env -u LD_PRELOAD -u VKB_PROFILE_FAKE_MISSING -u VKB_PROFILE_HIDE_EXTS -u VKB_PROFILE_FAKE_API timeout 180 "$out/crash_contain_check" --spin >"$d/t.log" 2>&1
stop
dumps=0 same=0
for f in "$d"/c/stuck-spirv/*.spv; do
  [ -f "$f" ] || continue
  dumps=$((dumps+1))
  for k in "$d"/known/*.spv; do cmp -s "$f" "$k" && { same=$((same+1)); break; }; done
done
[ "$dumps" -ge 2 ] && [ "$same" = "$dumps" ]
step $? "5 stuck-spirv dump: $same of $dumps file(s) are the program's own shaders byte for byte"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
