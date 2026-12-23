#!/bin/bash
# PIPEEVICT: VKBRIDGE_PIPE_EVICT=1 destroys the driver's pipelines that were never bound while memory is low
# (vkb_mem_low; imitated with VKBRIDGE_FAKE_MEMAVAIL_MB / _MEMTOTAL_MB) and makes them again at their first vkCmdBindPipeline. Servers of their own on lavapipe
# with the Arm errata layers installed (as lazypipe_test.sh). tests/lazypipe_check evict makes the lazy step's 400 graphics + 40 compute pipelines, binds G1-G4 and C1
# in a command buffer it ENDS (its binds are replayed) and does not submit, waits 14 s (the server evicts), submits it (image A), makes a derivative of the evicted G9,
# binds G5-G8, G12, D, D2 and G10 (secondary) (image B), destroys 10 evicted pipelines never bound, leaves the rest alive at vkDestroyDevice.
# The driver's pipelines alive at the device's end are counted at the very bottom (server_children.c, VKBRIDGE_TEST_PIPE_LIVE=1).
#   1  low memory, evict on, age 0: every never-bound pipeline evicted (not G1-G4, C1, nor the ones the app destroyed), 7 re-made at their bind (G5-G8, G10, G12,
#      G9 for the derivative), 10 destroyed while evicted, the driver's pipelines alive at the end far under the plain run's
#   2  the same picture (image A, B, compute) as a server without VKBRIDGE_PIPE_EVICT, which keeps every pipeline alive
#   3  memory plentiful, evict on: nothing evicted, same picture
#   4  low memory, age 3600 s: nothing evicted (a pipeline younger than the age is never evicted)
#   5  race: tests/lazypipe_check evictrace makes 399 pipelines one by one, submits a draw with a young or old one after each create (2 ms apart) while the evictor runs
#      (age 0.02 s, tick 50 ms, 20 at a time), then binds each once: the same picture as a server that evicts nothing, evictions and re-makes both > 0, no failed make
#   6  evict + VKBRIDGE_LAZY_PIPES=1 in a second session: the deferred ones are stand-ins (no driver pipeline to evict), the rest as step 1, same picture
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pipeevict-$$.sock
icd=${VKB_LVP_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
trap 'stop; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
start() { # start <cache dir> <log> [env...]
  local c=$1 l=$2; shift 2
  rm -f "$sock"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_LAZY_PIPES -u VKBRIDGE_ASYNC_COMPILE -u VKBRIDGE_SHARE_PIPES -u VKBRIDGE_PIPE_EVICT \
      VKBRIDGE_FAKE_MISSING=bc VKBRIDGE_FAKE_DRIVER_VERSION='r44p1@Mali-G720-Immortalis MC12' VKBRIDGE_TEST_PCACHE_GROW=1 VKBRIDGE_TEST_PIPE_LIVE=1 \
      MESA_SHADER_CACHE_DISABLE=true VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= "$@" \
      "$out/vkbridge-server" --socket "$sock" --log "$l" --cache-dir "$c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
check() { # check <name> <step> [wait s]; with memory low imitated, the client starts once the server has said "memory low" (a loaded host is slow to get there)
  if [ -n "$waitlow" ]; then for _ in $(seq 300); do grep -q 'memory low: ' "$work/$1.log" && break; sleep 0.1; done; fi
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 150 "$out/lazypipe_check" "$2" ${3:-14} >"$work/$1.out" 2>&1; rc=$?
  for _ in $(seq 50); do grep -q 'test: device .* ends with' "$work/$1.log" && break; sleep 0.1; done
  sleep 0.5; stop
}
has() { echo "$1" | grep -q -- "$2"; }
hashes() { grep -E '^(image|compute) ' "$work/$1.out" | tr '\n' ' '; }
alive() { grep -o 'ends with [0-9]* driver pipeline' "$work/$1.log" | grep -o '[0-9]*' | sort -n | tail -1; }
evl() { grep -o 'pipe evict, device [0-9]*: .*(device end)' "$work/$1.log" | tail -1; }
num() { echo "$1" | grep -oE "$2" | head -1 | grep -oE '[0-9]+' | head -1; }
slow=VKBRIDGE_PCACHE_SLOW_MS=100000
low="VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=500"
ev="VKBRIDGE_PIPE_EVICT=1 VKBRIDGE_PIPE_EVICT_AGE_S=0 VKBRIDGE_PIPE_EVICT_TICK_MS=200"

# 1 evict under low memory
start $work/c1 $work/e1.log $ev $low $slow
waitlow=1 check e1 evict; r1=$rc
l=$(evl e1); a1=$(alive e1); ne=$(num "$l" 'evicted [0-9]+'); nm=$(num "$l" 're-made [0-9]+'); nd=$(num "$l" 'destroyed while evicted [0-9]+')
# 399 graphics (G0-G10, G12-G399; G11 was destroyed at once) + C0-C39 + CI + CL (D, FR: flags) = 441; bound before the wait: G1-G4, C1 = 5
[ $r1 = 0 ] && [ "${ne:-0}" = 436 ]
step $? "evict: 436 never-bound pipelines evicted (not G1-G4, C1: bound; rc $r1): ${l:-no pipe evict line}"
[ "${nm:-0}" = 7 ] && [ "${nd:-0}" = 10 ]
step $? "evict: ${nm:-?} re-made at their bind (G5-G8, G10, G12, G9 = the derivative's base; want 7), ${nd:-?} destroyed while evicted (want 10)"
# plain run: all alive
start $work/c2 $work/p2.log $low $slow
waitlow=1 check p2 evict; r2=$rc
a2=$(alive p2)
[ "${a1:-9999}" -le 60 ] && [ "${a2:-0}" -ge 400 ]
step $? "evict: driver pipelines alive at the device's end ${a1:-?} vs ${a2:-?} without VKBRIDGE_PIPE_EVICT (want <= 60 vs >= 400)"
# 2 same picture
[ $r1 = 0 ] && [ $r2 = 0 ] && [ -n "$(hashes e1)" ] && [ "$(hashes e1)" = "$(hashes p2)" ] && ! grep -q '(0 pixels drawn)' "$work/e1.out" && [ "$(grep -c '^image' "$work/e1.out")" = 2 ]
step $? "same picture, evicted or not: $(hashes e1)| plain: $(hashes p2)"
# 3 memory plentiful
start $work/c3 $work/e3.log $ev VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=6000 $slow
check e3 evict; r3=$rc
l=$(evl e3); a3=$(alive e3)
[ $r3 = 0 ] && [ "$(num "$l" 'evicted [0-9]+')" = 0 ] && [ "${a3:-0}" -ge 400 ] && [ "$(hashes e3)" = "$(hashes p2)" ]
step $? "memory plentiful: nothing evicted, ${a3:-?} alive, same picture (rc $r3): ${l:-no pipe evict line}"
# 4 age
start $work/c4 $work/e4.log $ev VKBRIDGE_PIPE_EVICT_AGE_S=3600 $low $slow
waitlow=1 check e4 evict; r4=$rc
l=$(evl e4); a4=$(alive e4)
[ $r4 = 0 ] && [ "$(num "$l" 'evicted [0-9]+')" = 0 ] && [ "${a4:-0}" -ge 400 ] && [ "$(hashes e4)" = "$(hashes p2)" ]
step $? "age 3600 s: nothing evicted, ${a4:-?} alive, same picture (rc $r4): ${l:-no pipe evict line}"
# 5 race
start $work/c6 $work/r6.log $ev VKBRIDGE_PIPE_EVICT_AGE_S=0.02 VKBRIDGE_PIPE_EVICT_TICK_MS=50 VKBRIDGE_PIPE_EVICT_BATCH=20 $low $slow
waitlow=1 check r6 evictrace; r6=$rc
start $work/c7 $work/r7.log $low $slow
check r7 evictrace; r7=$rc
l=$(evl r6); ne=$(num "$l" 'evicted [0-9]+'); nm=$(num "$l" 're-made [0-9]+')
[ $r6 = 0 ] && [ $r7 = 0 ] && [ -n "$(hashes r6)" ] && [ "$(hashes r6)" = "$(hashes r7)" ] && [ "${ne:-0}" -gt 20 ] && [ "${nm:-0}" -gt 5 ] && has "$l" 'failed makes 0'
step $? "race: binds against the evictor, evicted ${ne:-?}, re-made ${nm:-?}, picture $(hashes r6)| plain: $(hashes r7) (rc $r6 $r7): ${l:-no pipe evict line}"
# 6 evict + lazy deferral, second session
start $work/c5 $work/l5.log VKBRIDGE_LAZY_PIPES=1 $slow
VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/lazypipe_check" learn >"$work/l5.out" 2>&1; rl=$?
sleep 0.5; stop
start $work/c5 $work/e5.log VKBRIDGE_LAZY_PIPES=1 $ev $low $slow
waitlow=1 check e5 evict; r5=$rc
l=$(evl e5); a5=$(alive e5)
[ $rl = 0 ] && [ $r5 = 0 ] && [ -n "$l" ] && [ "$(hashes e5)" = "$(hashes p2)" ] && [ "${a5:-9999}" -le 60 ]
step $? "evict + deferral (second session): same picture, ${a5:-?} alive (rc $rl $r5): ${l:-no pipe evict line}"

[ $fails = 0 ] && echo "OK: 7 steps (pipe evict: never-bound driver pipelines destroyed at low memory, made again at their bind)" || { echo "FAILED: $fails of 7 steps (KEEP=1 keeps $work)"; exit 1; }
