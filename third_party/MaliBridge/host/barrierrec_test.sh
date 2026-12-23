#!/bin/bash
# The crash line names a replayed barrier's size (server_crashctx.c, VKB_ARGS_BARRIER2). A Mali-G925 tablet 11-21, Silent Hill 2:
# the server died with 'stack corruption detected' inside Mali's vkCmdPipelineBarrier2 during a replay and the line could not say
# how many barriers the call held. barrierrec_check records one barrier2 with 1 memory, 2 buffer and 40 image barriers;
# VKBRIDGE_TEST_CRASH_CMD=vkCmdPipelineBarrier2 makes the server's driver call fault (contained):
#   1  the server says it contained a fault in the replay of vkCmdPipelineBarrier2;
#   2  the crash line says 'barrier: 1 memory, 2 buffer, 40 image barrier(s)';
#   3  without the test fault the barrier goes on (no crash line, the program ends normally).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d); srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; [ -n "${KEEP:-}" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
start() {
  local name=$1; shift
  sock=${work:?}/$name.sock
  env VKBRIDGE_PROBE=0 "$@" VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
run() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/barrierrec_check"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }

start rec VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkCmdPipelineBarrier2
run >"$work/rec.out" 2>&1
if grep -q "^SKIP" "$work/rec.out"; then grep -m1 "^SKIP" "$work/rec.out"; exit 0; fi
sleep 0.3
grep -q 'CONTAINED driver crash: .*vkCmdPipelineBarrier2' "$work/rec.log"
step $? "1 contained fault in vkCmdPipelineBarrier2 ($(grep -m1 -o 'CONTAINED driver crash: [^;]*' "$work/rec.log" | cut -c1-120))"
grep -q 'barrier: 1 memory, 2 buffer, 40 image barrier(s)' "$work/rec.log"
step $? "2 crash line names the barrier's size ($(grep -m1 -o 'barrier: [^|]*' "$work/rec.log" | cut -c1-120))"
stop
start ok
run >"$work/ok.out" 2>&1
grep -q 'DONE vkDeviceWaitIdle 0' "$work/ok.out" && ! grep -q 'CONTAINED driver crash' "$work/ok.log"
step $? "3 without the test fault the barrier goes on ($(tail -1 "$work/ok.out"))"
stop
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
