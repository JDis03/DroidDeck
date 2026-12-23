#!/bin/bash
# Who holds the server's memory when it jumps (a player log: heap 578 -> 2047 MB in one 5 s window during Steam's shader
# pre-cache on a Mali-G925, with one compile spinning on another device; the 5 s mem: lines could not say whether the
# spinning compile or the other replay device held it). Log only. A server of its own per step:
#   1  a device that holds 64 MB (VKBRIDGE_TEST_DEVICE_HOLD_MB=64) and a process that exits without destroying it:
#      "device N gone (its process exited): the server's heap -X MB, memory -Y MB" with Y in 56..72 (the memory figure: glibc's
#      mallinfo does not count a block it mmaps, bionic's does, so the test reads the resident one);
#   2  a compile that spins and grows (VKBRIDGE_TEST_CRASH_PIPELINE=spin, VKBRIDGE_TEST_SPIN_GROW_MB=48 per 0.25 s, at most
#      512 MB) beside a process that holds memory: the 'still running after' line says the server's memory since the
#      compile started (>= 64 MB); a 'memory growing: +N MB in 1.0 s' line names the running vkCreateGraphicsPipelines
#      of crash_contain_check; the spinning compile's own line at its limit says >= 256 MB;
#      its device ends destroyed, or (compile stopped for good) left alive: both are its end;
#   3  nothing held (no hold, no spin): a 'device N gone' line whose memory change is within 40 MB (the driver's own device
#      memory goes too) and no 'memory growing' line.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-heapowner-$$.sock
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
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_HEAPKIND "$@" \
      VKBRIDGE_PROBE=0 VKBRIDGE_FAKE_MEMTOTAL_MB=16000 VKBRIDGE_FAKE_MEMAVAIL_MB=12000 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
gone_mb() { grep -o "device [0-9]* gone ($1): the server's heap [-+0-9]* MB, memory [-+0-9]* MB" "$log" | head -1 | grep -o '[-+][0-9]*' | tail -1; }
# wait until the line is in the log (the cleanup runs after the client is gone)
wait_for() { for _ in $(seq 50); do grep -q "$1" "$log" && return 0; sleep 0.1; done; return 1; }

# 1
start hold VKBRIDGE_TEST_DEVICE_HOLD_MB=64
timeout 60 "$out/heapkind_check" 1 >$work/1.out 2>&1; rc=$?
wait_for "gone (its process exited)"
x=$(gone_mb "its process exited")
[ $rc = 0 ] && [ -n "$x" ] && [ "$x" -le -56 ] && [ "$x" -ge -72 ]
step $? "1 device holding 64 MB, process exited: $(grep -o "device [0-9]* gone .*" "$log" | head -1)"
stop

# 2
start spin VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_TEST_SPIN_GROW_MB=48 VKBRIDGE_COMPILE_WARN_S=1 VKBRIDGE_COMPILE_TIMEOUT_S=3
timeout 60 "$out/heapkind_check" 25 >$work/2h.out 2>&1 &
hk=$!
sleep 2
timeout 180 "$out/crash_contain_check" --spin >$work/2.out 2>&1
kill $hk 2>/dev/null; wait $hk 2>/dev/null
# The spinning compile is stopped for good (busy at twice its limit): since the compile watchdog park (a54da93) its device is
# left alive, never destroyed under the driver ('device N is left alive: ... stopped for good'); before, 'device N gone (destroyed)'.
wait_for "gone (destroyed)\|is left alive: .*stopped for good"
w=$(grep -o "still running after [0-9.]* s.*" "$log" | grep -o "the server's memory +[0-9]* MB since it started" | head -1 | grep -o '[0-9]*' | head -1)
g=$(grep -o "memory growing: +[0-9]* MB in [0-9.]* s.*" "$log" | grep "crash_contain_c.*vkCreateGraphicsPipelines" | head -1)
l=$(grep -o "at its limit ([0-9.]* s): the server's memory +[0-9]* MB" "$log" | head -1 | grep -o '+[0-9]*' | tr -d +)
[ -n "$w" ] && [ "$w" -ge 64 ] && [ -n "$g" ] && [ -n "$l" ] && [ "$l" -ge 256 ] && grep -qE "device [0-9]* (gone \(destroyed\)|is left alive: .*stopped for good)" "$log"
step $? "2 spinning compile that grows: warn +${w:-?} MB, at its limit +${l:-?} MB, growing line: ${g:-none}"
stop

# 3
start quiet
timeout 60 "$out/heapkind_check" 6 >$work/3.out 2>&1; rc=$?
wait_for "gone (its process exited)"
x=$(gone_mb "its process exited")
[ $rc = 0 ] && [ -n "$x" ] && [ "${x#[-+]}" -le 40 ] && ! grep -q "memory growing" "$log"
step $? "3 nothing held: memory ${x:-?} MB at the device's end, $(grep -c 'memory growing' "$log") growing line(s)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
