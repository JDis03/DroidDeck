#!/bin/bash
# A crash on the driver's compiler thread AFTER the compile watchdog interrupted the compile it served (v0.5.6 player
# logs: 'TIMED OUT ... 10.1 s', then SIGSEGV on "mali-compiler" 4.7 s later at pc 0 - a call through a null pointer
# from the worker's job loop, on the thread whose call had just been interrupted and had started the fallback compile;
# another: 'TIMED OUT ... 10.2 s', the client gone and its device cleaned up, then SIGSEGV on "mali-compiler" at an
# address in no mapping inside a hole the size of a connection thread's 4 MB stack). The watchdog leaves the driver
# call with siglongjmp (server_guard.c on_timeout_sig): the call's frames are abandoned and the thread reuses that
# stack at once (the fallback compile, the next request), or frees it when the thread ends. Whatever the driver's
# worker still holds there (its job, a completion record, a callback) is then garbage.
# Imitation: VKBRIDGE_TEST_CRASH_PIPELINE=stackjob (server_guard.c sj_compile): the marked fragment pipeline's compile
# puts a 4 KB job record on its own stack, hands it to a "mali-compiler" thread and waits for ever; the worker reads
# the record VKBRIDGE_TEST_JOB_LATE_S later and faults in libc, as the driver did, when it was overwritten.
# crash_contain_check --standin (the pipeline asked for twice). A server of its own, VKBRIDGE_COMPILE_TIMEOUT_S=2:
#   1 the compile is interrupted, the program gets the stand-in both times, and the server is still alive after the
#     worker read its job: no crash, the worker's "record ... intact" line (red on the longjmp watchdog);
#   2 the interrupted compile does not keep a core busy (it was a compile that never ends): the server's CPU time over
#     the 2 s after the worker's read is under 0.5 s.
# Then what keeps the call alive after its caller went on (compile runners), each run a server of its own:
#   3 a compile that ends at 1.5 x the limit (=slow, 3 s of 2): the program still gets the stand-in at the limit, the call ends
#     in the driver on its runner ("ended in the driver after 3.x s"), its late pipeline is destroyed, no crash;
#   4 the program destroys its shader modules right after the stand-in came back (CC_DESTROY_MODULES=1, as DXVK does): those
#     destroys wait for the call still in the driver and are done when it ends;
#   5 the program destroys its device while that call still runs: the teardown waits for it (0 left in the driver);
#   6 a compile that spins on the calling thread for ever (=stackjob, VKBRIDGE_TEST_JOB_SPIN=1, the worker reads at 5 s):
#     stopped where it is at twice the limit (the park floor set to it: VKBRIDGE_COMPILE_PARK_FLOOR_S=4), its stack record still intact at the worker's read, no crash, no CPU after;
#   7 the cap (VKBRIDGE_COMPILE_HELD_MAX=1, =spin, two marked pipelines): the second compile runs on the calling thread with
#     the interrupt as before, both get the stand-in, no crash;
#   8 the cost line (crash_contain_check --many 40, no limit reached): its parts (copy, the runner's wake, the caller's wake)
#     sum to its total, and the runners started and the driver's own time are given.
# Then the two ways an interrupted compile could still be cut off under the driver's own worker (VKBRIDGE_TEST_JOB_SLEEP=1: the
# compile waits asleep on its "mali-compiler" thread, as Mali's does):
#   9 past the cap (VKBRIDGE_COMPILE_HELD_MAX=1) the compile on the calling thread is not jumped out of while it is asleep in the
#     driver: it waits for its worker and is built (a CPU-busy one, step 7, is still interrupted);
#   10 a device destroyed while its compile is still in the driver past the teardown's bound is left alive, and destroyed once the
#     compile ended (the process's clean-up waits for it), never under it.
# Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
fails=0
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-compthread-$$.sock
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
cpu_ticks() { awk '{print $14 + $15}' /proc/$srv/stat 2>/dev/null; }

rm -f "$sock"
env VKBRIDGE_TEST_CRASH_PIPELINE=stackjob VKBRIDGE_TEST_JOB_LATE_S=4 VKBRIDGE_COMPILE_WARN_S=1 VKBRIDGE_COMPILE_TIMEOUT_S=2 VKBRIDGE_PROBE=0 \
  VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
  "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
t0=$(date +%s.%N)
VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/crash_contain_check" --standin >"$work/t.log" 2>&1
rc=$?
res=$(grep -o '^RESULT [0-9]* [a-z]*' "$work/t.log" | awk '{print $3}' | tr '\n' ' ')
# the worker reads its job 4 s after the compile started (about 2 s after the interrupt)
left=$(awk -v t0="$t0" -v now="$(date +%s.%N)" 'BEGIN { d = t0 + 5.5 - now; print (d > 0 ? d : 0) }')
sleep "$left"
c1=$(cpu_ticks)
sleep 2
c2=$(cpu_ticks)
alive=0; kill -0 $srv 2>/dev/null && alive=1
crashed=$(grep -c 'crashed with signal' "$work/server.log")
intact=$(grep -c "record on the calling thread's stack was intact" "$work/server.log")
over=$(grep -c "record on the interrupted call's stack was overwritten" "$work/server.log")
timed=$(grep -c 'TIMED OUT' "$work/server.log")
[ "$timed" -ge 1 ] && [ "$res" = "standin standin " ] && [ "$alive" = 1 ] && [ "$crashed" = 0 ] && [ "$intact" = 1 ] && [ "$over" = 0 ]
step $? "1 interrupted compile, worker reads its job late: program '$res'(rc $rc), $timed interrupted, server alive=$alive, crashed=$crashed, job record intact=$intact overwritten=$over"
hz=$(getconf CLK_TCK)
used=$(awk -v a="${c1:-0}" -v b="${c2:-0}" -v hz="$hz" 'BEGIN { printf "%.2f", (b - a) / hz }')
[ "$alive" = 1 ] && awk -v u="$used" 'BEGIN { exit !(u < 0.5) }'
step $? "2 no core kept busy by the interrupted compile: server CPU ${used} s over 2 s"
kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=

# boot <log> <env...>: a server of its own
boot() {
  local log=$1; shift
  rm -f "$sock"
  env "$@" VKBRIDGE_COMPILE_WARN_S=1 VKBRIDGE_PROBE=0 VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c-$(basename "$log" .log)" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
client() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/crash_contain_check" "$@"; }
results() { grep -o '^RESULT [0-9]* [a-z]*' "$1" | awk '{print $3}' | tr '\n' ' '; }

# 3-5: ends at 1.5 x the limit; the program destroys its modules and then its device while it runs
L=$work/slow.log
boot "$L" VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=3 VKBRIDGE_COMPILE_TIMEOUT_S=2
CC_DESTROY_MODULES=1 client --standin >"$work/t3.log" 2>&1
res=$(results "$work/t3.log")
sleep 0.5
alive=0; kill -0 $srv 2>/dev/null && alive=1
kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
crashed=$(grep -c 'crashed with signal' "$L")
endl=$(grep -m1 'ended in the driver after' "$L")
el=$(echo "$endl" | sed -n 's/.*ended in the driver after \([0-9.]*\) s.*/\1/p')
late=$(echo "$endl" | grep -c ' 1 late pipeline(s) destroyed')
[ "$res" = "standin standin " ] && [ "$alive" = 1 ] && [ "$crashed" = 0 ] && [ "$late" = 1 ] && awk -v e="${el:-0}" 'BEGIN { exit !(e >= 2.5 && e < 6) }'
step $? "3 a compile ending at 1.5 x the limit ends on its runner: program '$res', ended after ${el:-?} s, late pipeline destroyed=$late, crashed=$crashed, alive=$alive"
waits=$(grep -c 'the destroy of shader module [0-9a-f]* on device [0-9]* waits for the interrupted compile' "$L")
done_n=$(echo "$endl" | sed -n 's/.* \([0-9]*\) destroy(s) that waited for it done.*/\1/p')
[ "$waits" -ge 1 ] && [ "${done_n:-0}" = "$waits" ] && [ "$crashed" = 0 ]
step $? "4 module destroys after the stand-in wait for the call still in the driver: $waits waited, ${done_n:-0} done at its end"
settle=$(grep -m1 'waited [0-9.]* s for its interrupted compile(s) before it goes' "$L")
left=$(echo "$settle" | sed -n 's/.*before it goes: \([0-9]*\) still in the driver.*/\1/p')
[ -n "$settle" ] && [ "$left" = 0 ] && [ "$crashed" = 0 ]
step $? "5 the device destroyed while that call ran waited for it: '${settle#*device }'"

# 6: spins on the calling thread for ever; the worker reads its record at 5 s, after the stop at twice the limit
L=$work/park.log
boot "$L" VKBRIDGE_TEST_CRASH_PIPELINE=stackjob VKBRIDGE_TEST_JOB_SPIN=1 VKBRIDGE_TEST_JOB_LATE_S=5 VKBRIDGE_COMPILE_TIMEOUT_S=2 VKBRIDGE_COMPILE_PARK_FLOOR_S=4
t0=$(date +%s.%N)
client --standin >"$work/t6.log" 2>&1
res=$(results "$work/t6.log")
left=$(awk -v t0="$t0" -v now="$(date +%s.%N)" 'BEGIN { d = t0 + 6.5 - now; print (d > 0 ? d : 0) }')
sleep "$left"
c1=$(cpu_ticks); sleep 2; c2=$(cpu_ticks)
alive=0; kill -0 $srv 2>/dev/null && alive=1
used=$(awk -v a="${c1:-0}" -v b="${c2:-0}" -v hz="$hz" 'BEGIN { printf "%.2f", (b - a) / hz }')
kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
crashed=$(grep -c 'crashed with signal' "$L")
parked=$(grep -c 'stopped where it is for good' "$L")
intact=$(grep -c "record on the calling thread's stack was intact" "$L")
over=$(grep -c "record on the interrupted call's stack was overwritten" "$L")
[ "$res" = "standin standin " ] && [ "$alive" = 1 ] && [ "$crashed" = 0 ] && [ "$parked" = 1 ] && [ "$intact" = 1 ] && [ "$over" = 0 ] && awk -v u="$used" 'BEGIN { exit !(u < 0.5) }'
step $? "6 a compile spinning for ever is stopped where it is: program '$res', stopped=$parked, record intact=$intact overwritten=$over, crashed=$crashed, alive=$alive, CPU ${used} s over 2 s after"

# 7: the cap
L=$work/cap.log
boot "$L" VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_COMPILE_HELD_MAX=1 VKBRIDGE_COMPILE_TIMEOUT_S=1
client --standin2 >"$work/t7.log" 2>&1
res=$(results "$work/t7.log")
alive=0; kill -0 $srv 2>/dev/null && alive=1
kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
crashed=$(grep -c 'crashed with signal' "$L")
capped=$(grep -c 'further compiles run on the calling thread' "$L")
timed=$(grep -c 'TIMED OUT' "$L")
[ "$res" = "standin standin standin standin " ] && [ "$alive" = 1 ] && [ "$crashed" = 0 ] && [ "$capped" = 1 ] && [ "$timed" -ge 2 ]
step $? "7 past the cap a compile runs on the calling thread as before: program '$res', capped=$capped, $timed interrupted, crashed=$crashed, alive=$alive"

# 8: the cost line's parts (copy, the runner's wake, the caller's wake) sum to its total, and the driver's own time and the
#    runners started are given (what the hand-off costs on a phone is read from these parts)
L=$work/cost.log
boot "$L"
client --many 40 >"$work/t8.log" 2>&1
kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
cl=$(grep -m1 'compile runners: [0-9]* pipeline call' "$L")
read -r tot cp wk bk nr <<<"$(echo "$cl" | sed -n 's/.*, \([0-9.]*\) us each on average.*: copy \([0-9.]*\) us, runner.s wake \([0-9.]*\) us, caller.s wake \([0-9.]*\) us each; \([0-9]*\) runner(s) started; driver [0-9.]* ms each.*/\1 \2 \3 \4 \5/p')"
grep -q '^MANY 40 ' "$work/t8.log" && [ -n "$nr" ] && [ "$nr" -ge 1 ] && awk -v t="$tot" -v a="$cp" -v b="$wk" -v c="$bk" 'BEGIN { d = t - a - b - c; if (d < 0) d = -d; exit !(t > 0 && d <= 0.05 * t + 0.3) }'
step $? "8 the cost line's parts sum to its total: total ${tot:-?} us = copy ${cp:-?} + runner's wake ${wk:-?} + caller's wake ${bk:-?}; ${nr:-?} runner(s) started"

# 9: past the cap, a compile asleep in the driver (its caller waits on the driver's own "mali-compiler" thread, the crash's
#    shape) is not jumped out of at its limit: the second marked pipeline runs on the calling thread (cap 1, the first one held),
#    waits for its worker, and is built; both job records intact, no crash
L=$work/capsleep.log
boot "$L" VKBRIDGE_TEST_CRASH_PIPELINE=stackjob VKBRIDGE_TEST_JOB_SLEEP=1 VKBRIDGE_TEST_JOB_LATE_S=4 VKBRIDGE_COMPILE_HELD_MAX=1 VKBRIDGE_COMPILE_TIMEOUT_S=2
t0=$(date +%s.%N)
client --standin2 >"$work/t9.log" 2>&1
res=$(results "$work/t9.log")
# every worker has read its job (the last compile starts by about 6.5 s, its worker reads 4 s later)
left=$(awk -v t0="$t0" -v now="$(date +%s.%N)" 'BEGIN { d = t0 + 12 - now; print (d > 0 ? d : 0) }')
sleep "$left"
alive=0; kill -0 $srv 2>/dev/null && alive=1
kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
crashed=$(grep -c 'crashed with signal' "$L")
capped=$(grep -c 'further compiles run on the calling thread' "$L")
intact=$(grep -c "record on the calling thread's stack was intact" "$L")
over=$(grep -c "record on the interrupted call's stack was overwritten" "$L")
waitl=$(grep -c 'past its limit and asleep in the driver' "$L")
[ "${res%% *}" = standin ] && [ "$(echo "$res" | awk '{print $2}')" = real ] && [ "$alive" = 1 ] && [ "$crashed" = 0 ] && [ "$capped" = 1 ] && [ "$intact" -ge 2 ] && [ "$over" = 0 ] && [ "$waitl" -ge 1 ]
step $? "9 past the cap a compile asleep in the driver is waited for, not jumped out of: program '$res', capped=$capped, waited=$waitl, records intact=$intact overwritten=$over, crashed=$crashed, alive=$alive"

# 10: the program destroys its device (then its instance, then exits) while its interrupted compile is still asleep in the driver
#     past the teardown's bound (2 x 2 s + 2 s; the worker reads at 9 s and checks its device is still there): the device is left
#     alive at the bound and destroyed once the compile ended, no crash
L=$work/devlate.log
boot "$L" VKBRIDGE_TEST_CRASH_PIPELINE=stackjob VKBRIDGE_TEST_JOB_SLEEP=1 VKBRIDGE_TEST_JOB_LATE_S=9 VKBRIDGE_COMPILE_TIMEOUT_S=2
t0=$(date +%s.%N)
client --standin >"$work/t10.log" 2>&1
res=$(results "$work/t10.log")
left=$(awk -v t0="$t0" -v now="$(date +%s.%N)" 'BEGIN { d = t0 + 11 - now; print (d > 0 ? d : 0) }')
sleep "$left"
alive=0; kill -0 $srv 2>/dev/null && alive=1
kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
crashed=$(grep -c 'crashed with signal' "$L")
gone=$(grep -c 'was torn down while its compile was still in the driver' "$L")
intact=$(grep -c "record on the calling thread's stack was intact" "$L")
kept=$(grep -c 'is left alive: an interrupted compile of it is still in the driver' "$L")
endn=$(grep -n -m1 'ended in the driver after' "$L" | cut -d: -f1)
destn=$(grep -n 'exited without destroying device [0-9]*; cleaning up' "$L" | tail -1 | cut -d: -f1)
memn=$(grep -n 'waited [0-9.]* s for its interrupted compile(s) before it goes: 0 still in the driver' "$L" | tail -1 | cut -d: -f1)
[ "$res" = "standin standin " ] && [ "$alive" = 1 ] && [ "$crashed" = 0 ] && [ "$gone" = 0 ] && [ "$intact" = 1 ] && [ "$kept" -ge 1 ] && [ -n "$endn" ] && [ -n "$memn" ] && [ "$memn" -gt "$endn" ]
step $? "10 a device whose compile outlives the teardown's bound is kept until it ends: program '$res', left alive=$kept, ended at line ${endn:-none}, settled at line ${memn:-none} (cleanup line ${destn:-none}), device torn down under it=$gone, record intact=$intact, crashed=$crashed, alive=$alive"

if [ $fails = 0 ]; then echo "OK: 10 steps"; else echo "FAILED: $fails of 10 steps"; exit 1; fi
