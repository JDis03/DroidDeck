#!/bin/bash
# VKBRIDGE_BIND_FASTPATH (server_emu_divisor.c; Elden Ring piece 5) on a Mali-G925-like server (KHR divisor without the zero divisor:
# emulated whole), a server of its own per step:
#   1  on, divisor_check DIVISOR_LATE=1: a pipeline without divisors bound and drawn (fast path: 'bind fast path ... 1 graphics binds
#      skipped'), then a divisor pipeline made and drawn in a second command buffer: right picture, 'bind fast path off from now on
#      this device ... 1 binds skipped before'
#   2  on, the whole divisor_check (baked + dynamic strides, firstInstance 0/4) and --core14: every PASS
#   3  off: DIVISOR_LATE=1 right picture, no fast path line
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bindfast-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_BIND_FASTPATH -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE "$@" VKBRIDGE_FAKE_MISSING=divisorzero,VK_EXT_vertex_attribute_divisor \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_MAX_API VKBRIDGE_SYNC VKBRIDGE_BIND_FASTPATH
export VKBRIDGE_HIDE_EXTS=VK_EXT_vertex_attribute_divisor
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# 1
start late VKBRIDGE_BIND_FASTPATH=1
DIVISOR_LATE=1 timeout 60 "$out/divisor_check" >$work/late.out 2>&1; rc=$?
stop
on=$(grep -c "bind fast path on (VKBRIDGE_BIND_FASTPATH=1)" "$log")
sk=$(grep -c "bind fast path (VKBRIDGE_BIND_FASTPATH=1): 1 graphics binds skipped" "$log")
offl=$(grep -c "bind fast path off from now on this device: pipeline .* has emulated divisor bindings (bindings 0x[0-9a-f]*); 1 binds skipped before" "$log")
em=$(grep -c "lacks vertexAttributeInstanceRateZeroDivisor; emulated instead" "$log")
[ $rc = 0 ] && grep -q "^PASS late: divisor pipeline made after a fast-path draw" $work/late.out && [ "$on" -ge 1 ] && [ "$sk" = 1 ] && [ "$offl" = 1 ] && [ "$em" -ge 1 ]
step $? "on, late divisor pipeline: $(grep 'late: divisor' $work/late.out | cut -c1-120); emulated $em, fast path on $on, skipped line $sk, off line $offl"
# 2
start all VKBRIDGE_BIND_FASTPATH=1
timeout 60 "$out/divisor_check" >$work/all.out 2>&1 && timeout 60 "$out/divisor_check" --core14 >>$work/all.out 2>&1; rc=$?
stop
[ $rc = 0 ] && ! grep -q "^FAIL" $work/all.out && [ "$(grep -c '^PASS' $work/all.out)" -ge 6 ]
step $? "on, divisor_check + --core14: $(grep -c '^PASS' $work/all.out) passed, $(grep -c '^FAIL' $work/all.out) failed"
# 3
start off
DIVISOR_LATE=1 timeout 60 "$out/divisor_check" >$work/off.out 2>&1; rc=$?
stop
[ $rc = 0 ] && grep -q "^PASS late: divisor pipeline made after a fast-path draw" $work/off.out && ! grep -q "bind fast path" "$log"
step $? "off: late divisor pipeline $(grep -c '^PASS late: divisor' $work/off.out) pass, fast path lines $(grep -c 'bind fast path' "$log")"

[ $fails = 0 ] && echo "OK: bind fast path skips binds until a divisor pipeline exists; a late divisor pipeline draws right; off unchanged" || echo "FAILED: $fails of $steps"
[ $fails = 0 ]
