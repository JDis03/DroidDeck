#!/bin/bash
# Stuck timelines (server_wait.c): a timeline signal that was submitted and never came, said with its batch's waits and the
# device's last driver fault line; a wait going on for long said with what was submitted to end it; VKBRIDGE_FAULT_UNSTICK=1
# signals a dropped one from the host once the faults stop. Why: Resident Evil Village on a Mali-G925 r49p1 tablet sits on
# 'Loading...' for good in about half the starts, the GPU idle, after a GPU fault the driver logged and hid; no line said whether
# the driver dropped the work of a submission caught by the fault or the game never submitted what it waits for.
# The host has no such driver: VKBRIDGE_TEST_UNSTICK_DROP=1 sends the first vkQueueSubmit with its signals left out (the work
# dropped), VKBRIDGE_TEST_DRIVER_LOG=2:mali:<line> imitates the fault line after the 2nd submission, and
# VKBRIDGE_TEST_UNSTICK_MS=300,100,300 shortens the 10 s age, the 2 s check period and the 10 s quiet time. LAVAPIPE ONLY.
#   1  log only: the drop + the fault line: a 'stuck timeline' line (signalled to 1, read 0, waits met, the fault line after it
#      was submitted), ONE 'stuck wait' line although the program waits again each 0.9 s (the highest value submitted to signal
#      it is 1, the fault line after the wait began); no 'unstick,' line; the wait is not
#      reached in 3 s; the program ends OK;
#   2  VKBRIDGE_FAULT_UNSTICK=1: the same, then an 'unstick,' line with result 0 and the wait reached;
#   3  the arm on, no fault line: the stuck line says there was none, no unstick, the wait not reached;
#   4  nothing dropped: no stuck lines, the wait reached at once;
#   5  the game's own wait (a timeline nothing signals), the arm on and the fault line: a 'stuck wait' line saying NOTHING
#      submitted signals it, no unstick of it;
#   6  VKBRIDGE_STUCK_LINES=0: no lines.
# Prints one line per step and "OK: N steps" / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$work"/*.sock; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

start() {
  local name=$1; shift
  sock=$work/$name.sock
  mkdir -p "$work/r-$name"
  env VKBRIDGE_PROBE=0 VKBRIDGE_REPORT_DIR="$work/r-$name" VKBRIDGE_TEST_UNSTICK_MS=300,100,300 "$@" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
client() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
FL='W mali: GROUP_ERROR_FATAL sideband(0xa0a00), status(0x270003c1) (imitated)'
sem() { grep -o "$1 0x[0-9a-f]*" "$work/$2.out" | grep -o '0x[0-9a-f]*'; }
show() { grep -E "stuck timeline|stuck wait|unstick" "$work/$1.log" | sed 's/.*vkbridge-server . //' | cut -c1-330 | sed 's/^/      /'; }

# 1 log only
start log VKBRIDGE_TEST_UNSTICK_DROP=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$FL"
client "$out/unstick_check" 3 >"$work/log.out" 2>&1; r=$?
sleep 0.3
L=$work/log.log; S=$(sem signalled log)
echo "  step 1: $(grep '^wait:' "$work/log.out")"; show log
[ $r = 0 ] && [ -n "$S" ] && grep -q "wait: not reached" "$work/log.out" &&
  grep -Eq "stuck timeline, device [0-9]+ \(pid [0-9]+, unstick_check\): semaphore $S signalled to 1 by a submission [0-9.]+ s ago, read 0; its batch waits on 0x[0-9a-f]+ for 1, read 1: waits met: the GPU had what it needed and did not signal \(dropped or hung\); the device's last driver fault line [0-9.]+ s ago \(1 burst\(s\)\), after it was submitted \(VKBRIDGE_FAULT_UNSTICK=1 would" "$L" &&
  grep -Eq "stuck wait, device [0-9]+ \(pid [0-9]+, unstick_check\): vkWaitSemaphores on $S for 1 going on [0-9.]+ s, read 0; the highest value submitted to signal it is 1, [0-9.]+ s ago: submitted and not done; the device's last driver fault line [0-9.]+ s ago \(1 burst\(s\)\), after the wait began" "$L" &&
  [ "$(grep -c 'stuck wait, device' "$L")" = 1 ] && ! grep -q "unstick, device" "$L"
step $? "1 log only: the stuck timeline and the stuck wait said, nothing signalled ($(tail -1 "$work/log.out"))"
stop

# 2 the arm on
start arm VKBRIDGE_TEST_UNSTICK_DROP=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$FL" VKBRIDGE_FAULT_UNSTICK=1
client "$out/unstick_check" 3 >"$work/arm.out" 2>&1; r=$?
sleep 0.3
L=$work/arm.log; S=$(sem signalled arm)
echo "  step 2: $(grep '^wait:' "$work/arm.out")"; show arm
[ $r = 0 ] && [ -n "$S" ] && grep -q "wait: reached" "$work/arm.out" &&
  grep -q "unstick ON (VKBRIDGE_FAULT_UNSTICK=1)" "$L" &&
  grep -Eq "stuck timeline, device [0-9]+ .*semaphore $S signalled to 1 .*waits met" "$L" &&
  grep -Eq "unstick, device [0-9]+ \(pid [0-9]+, unstick_check\): semaphore $S signalled to 1 from the host \(it read 0, [0-9.]+ s after its submission, [0-9.]+ s after the last driver fault line\): result 0" "$L"
step $? "2 VKBRIDGE_FAULT_UNSTICK=1: signalled from the host, the wait ends ($(tail -1 "$work/arm.out"))"
stop

# 3 the arm on, no fault line
start nofault VKBRIDGE_TEST_UNSTICK_DROP=1 VKBRIDGE_FAULT_UNSTICK=1
client "$out/unstick_check" 2 >"$work/nofault.out" 2>&1; r=$?
sleep 0.3
L=$work/nofault.log; S=$(sem signalled nofault)
echo "  step 3: $(grep '^wait:' "$work/nofault.out")"
[ $r = 0 ] && grep -q "wait: not reached" "$work/nofault.out" &&
  grep -Eq "stuck timeline, device [0-9]+ .*semaphore $S signalled to 1 .*waits met.*; no driver fault line on this device" "$L" &&
  ! grep -q "unstick, device" "$L"
step $? "3 the arm on, no fault line: said, not signalled ($(tail -1 "$work/nofault.out"))"
stop

# 4 nothing dropped
start clean VKBRIDGE_FAULT_UNSTICK=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$FL"
client "$out/unstick_check" 2 >"$work/clean.out" 2>&1; r=$?
sleep 0.3
L=$work/clean.log
echo "  step 4: $(grep '^wait:' "$work/clean.out")"
[ $r = 0 ] && grep -q "wait: reached" "$work/clean.out" && ! grep -Eq "stuck timeline|stuck wait|unstick, device" "$L"
step $? "4 nothing dropped: no lines ($(tail -1 "$work/clean.out"))"
stop

# 5 the game's own wait
start own VKBRIDGE_FAULT_UNSTICK=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$FL"
client "$out/unstick_check" 2 nosig >"$work/own.out" 2>&1; r=$?
sleep 0.3
L=$work/own.log; N=$(sem "never signalled" own)
echo "  step 5: $(grep '^wait:' "$work/own.out")"; show own
[ $r = 0 ] && [ -n "$N" ] && grep -q "wait: not reached" "$work/own.out" &&
  grep -Eq "stuck wait, device [0-9]+ \(pid [0-9]+, unstick_check\): vkWaitSemaphores on $N for 1 going on [0-9.]+ s, read 0; NOTHING submitted signals it \(highest submitted 0\): the game's own wait" "$L" &&
  [ "$(grep -c 'stuck wait, device' "$L")" = 1 ] && ! grep -q "unstick, device" "$L" && ! grep -q "stuck timeline" "$L"
step $? "5 the game's own wait: NOTHING submitted signals it, not signalled ($(tail -1 "$work/own.out"))"
stop

# 6 off
start off VKBRIDGE_TEST_UNSTICK_DROP=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$FL" VKBRIDGE_STUCK_LINES=0 VKBRIDGE_FAULT_UNSTICK=1
client "$out/unstick_check" 2 >"$work/off.out" 2>&1; r=$?
sleep 0.3
L=$work/off.log
[ $r = 0 ] && grep -q "wait: not reached" "$work/off.out" && ! grep -Eq "stuck timeline|stuck wait|unstick, device|unstick ON" "$L"
step $? "6 VKBRIDGE_STUCK_LINES=0: no lines ($(tail -1 "$work/off.out"))"
stop

[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps steps"
[ $fails = 0 ]
