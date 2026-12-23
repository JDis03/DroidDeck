#!/bin/bash
# Why a pipeline failed to build (server_report.c, server_guard.c account): a player log (PowerVR, a native
# Vulkan game) had '239 pipeline(s) failed to build' with no result code and no stage, so 'out of memory' and
# 'the compiler refused it' could not be told apart. VKBRIDGE_TEST_PIPELINE_FAIL=<VkResult> makes every pipeline
# create answer that result. A server of its own per step; heapkind_check makes 4 pipelines (the test reads N and wants the same N per result):
#   1  -1: the report's issue line names the result per count ('3 pipeline(s) failed to build: 3 out of host
#      memory') and the report lists the failed ones with their stage hashes ('failed: compute ... VK_ERROR_OUT_OF_HOST_MEMORY ... h-');
#   2  -3: the same with 'initialization failed (the driver's compiler refused it)';
#   3  no switch: no failure line at all;
#   4  (run 2) the same failed pipeline asked again: told at the 2nd/4th time, counted in the report, listed once.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-compilefail-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> [env...]
  local d=$work/$1; shift; stop; rm -f "$sock"; mkdir -p "$d/c"; sess=$d
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_TEST_PIPELINE_FAIL "$@" VKBRIDGE_PROBE=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$d/vkbridge-server.log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { timeout 60 "$out/heapkind_check" 1 >"$sess/client.out" 2>&1; sleep 6; stop; md="$sess/malibridge-report.md"; }
# same <issue line> <reason>: 'N pipeline(s) failed to build: N <reason>' with the same N, N >= 1 (heapkind_check makes 4)
same() { local a b; a=$(printf '%s' "$1" | sed -n 's/^heapkind_check: \([0-9]*\) pipeline(s) failed to build: \([0-9]*\) .*/\1/p'); b=$(printf '%s' "$1" | sed -n 's/^heapkind_check: \([0-9]*\) pipeline(s) failed to build: \([0-9]*\) .*/\2/p'); [ -n "$a" ] && [ "$a" -ge 1 ] && [ "$a" = "$b" ] && case $1 in *": $b $2"*) return 0;; esac; return 1; }
iss() { grep -o "heapkind_check: [0-9]* pipeline(s) failed to build[^|]*" "$md" 2>/dev/null | head -1; }
# 1
start oom VKBRIDGE_TEST_PIPELINE_FAIL=-1; run
i=$(iss)
same "$i" "out of host memory" && grep -q "failed: compute .*VK_ERROR_OUT_OF_HOST_MEMORY.*h-[0-9a-f]" "$md"
step $? "1 out of host memory: ${i:-no issue line} / $(grep -m1 -o 'failed: compute[^|]*' "$md" 2>/dev/null | cut -c1-120)"
# 2
start init VKBRIDGE_TEST_PIPELINE_FAIL=-3; run
i=$(iss)
same "$i" "initialization failed (the driver's compiler refused it)" && grep -q "failed: compute .*VK_ERROR_INITIALIZATION_FAILED.*h-[0-9a-f]" "$md"
step $? "2 initialization failed: ${i:-no issue line}"
# 4 (same run as 2): heapkind_check makes its 4 pipelines from ONE module, so the same failed pipeline is asked for 4 times
# (No Man's Sky log: 239-273 failed creates and no way to tell one pipeline retried from many failing once): the server
#   says so at the 2nd and 4th time, the report counts the repeats and lists the pipeline once with its count
grep -q "a compute pipeline that failed before was asked for again: failed 2 times.*VK_ERROR_INITIALIZATION_FAILED.*h-[0-9a-f]" "$sess/vkbridge-server.log" &&
  grep -q "failed before was asked for again: failed 4 times" "$sess/vkbridge-server.log" &&
  ! grep -q "failed before was asked for again: failed 3 times" "$sess/vkbridge-server.log" &&
  grep -q "heapkind_check: 3 of those were a pipeline that had failed before, asked for again (1 different failed pipeline(s); the most: 4 times)" "$md" &&
  [ "$(grep -c "^  - failed again: 4 times from [0-9]* s, last VK_ERROR_INITIALIZATION_FAILED: .*h-[0-9a-f]" "$md")" = 1 ]
step $? "4 the same failed pipeline asked again: $(grep -m1 -o "failed before was asked for again: failed [0-9]* times[^(]*" "$sess/vkbridge-server.log" 2>/dev/null | head -1) / $(grep -m1 -o "[0-9]* of those were a pipeline that had failed before[^|]*" "$md" 2>/dev/null | cut -c1-110) / $(grep -c "^  - failed again:" "$md" 2>/dev/null) listed"
# 3
start none; run
! grep -q "failed to build\|^  - failed:" "$md" && [ -f "$md" ]
step $? "3 no switch: no failure lines (report $( [ -f "$md" ] && echo written || echo MISSING))"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
