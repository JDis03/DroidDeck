#!/bin/bash
# The fault record: what was RUNNING when the driver logged a GPU fault it then hid (server_lostlog.c). Why: the same GPU write-fault
# family in RE8 on three Mali drivers: a tablet (G925 r49p1) logs 'GROUP_ERROR_FATAL' with a WRITE status and goes on
# with a stale picture, our Tab S10+ (G720 r44p1) logs '[MTK_SUPPRESS_DEVICE_LOST] broadcast_queues_reinitialize ... tag as
# needs_reinitialization' inside the bridge server (102 lines in one run), a player's POCO X6 Pro (G615 r44p1) loses the device.
# Where the driver hides the loss the loss record never fires, so nothing named the job. Now the server reads the driver's own
# log lines (liblog's process logger, Android 11+) and writes a record on the first line of each burst: the submissions with
# their command buffers, which were RUNNING (the app's own timeline signals read back, not guessed from later ones), the
# pipelines that write memory, the bridge's own dispatches and the images the command buffers write.
# The host has no such driver: VKBRIDGE_TEST_DRIVER_LOG=<list>:<tag>:<text> hands the server's log reader <text> after the
# device's submissions in <list> (n, n,m or a-b), on the submitting thread. LAVAPIPE ONLY (the default ICD here).
#   1  a submission waiting on a gate the host signals later carries the job (a storage-buffer-writing dispatch, a cleared 64x64
#      render target, a BC1 copy the bridge converts with VKBRIDGE_FAKE_MISSING=bc); a 'mali' GROUP_ERROR_FATAL line after the
#      2nd submission and again after the 3rd (one burst): ONE record, the earlier submission 'finished', the job's submission
#      'running at the event' (its timeline read below its signal) with its dispatch 'writes memory', the render target image,
#      the bridge's BC converter dispatch and the BC destination image named; the device's line counts 2 lines in 1 burst;
#      no loss record; the program ends OK;
#   2  the same program with no driver line: no fault record;
#   3  the marker in the bridge's own tag ('vkbridge', what our log lines carry): no record (the reader skips its own lines);
#   4  bounded: a line after each of 20 submissions with the burst gap at 0 ms (20 bursts): at most 8 records a run and one line
#      saying no more;
#   5  the MediaTek marker ('[MTK_SUPPRESS_DEVICE_LOST] broadcast_queues_reinitialize ... needs_reinitialization', the
#      server's own program name as the tag): a record too.
# 6 the line on a thread of no device (the driver's own thread: on a Mali-G925 tablet, 11-21, ER's 'GROUP_ERROR_FATAL' came on one,
#      and the server put the same line in records for ER, mangoapp, Xwayland and two steamwebhelpers): ONE 'fault line ...
#      process-wide' line naming the devices it was given to, and the device's record says it may not be the one that faulted;
#      step 1's line (on the submitting thread) has neither. VKBRIDGE_TEST_DRIVER_LOG_OTHER=1 hands the line from a thread of its own.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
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
  env VKBRIDGE_PROBE=0 VKBRIDGE_REPORT_DIR="$work/r-$name" "$@" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
client() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
rec() { grep "fault record" "$work/$1.log" | sed 's/.*vkbridge-server . //'; }
G925='W mali: GROUP_ERROR_FATAL sideband(0xa0a00), status(0x270003c1) (imitated)'

# 1 the job running at the driver's line
start job VKBRIDGE_FAKE_MISSING=bc "VKBRIDGE_TEST_DRIVER_LOG=2,3:mali:$G925"
client "$out/faultrec_check" >"$work/job.out" 2>&1; r=$?
sleep 0.5
J=$work/job.log
rt=$(grep -o 'render target image 0x[0-9a-f]*' "$work/job.out" | grep -o '0x[0-9a-f]*')
run=$(rec job | grep -m1 'running at the event')
nhead=$(grep -c "fault record, device [0-9]* (pid [0-9]*, faultrec_check): the driver logged a GPU fault" "$J")
echo "  step 1: $nhead record(s); running: $(echo "$run" | cut -c1-400)"
[ $r = 0 ] && kill -0 $srv 2>/dev/null && [ "$nhead" = 1 ] &&
  grep -q "fault record, device [0-9]* (pid [0-9]*, faultrec_check): the driver logged a GPU fault .*\"W mali: GROUP_ERROR_FATAL sideband(0xa0a00)" "$J" &&
  grep -Eq "fault record, device [0-9]*:   submission [0-9]+ of [0-9]+, [0-9.]+ s before the line: vkQueueSubmit, .*: finished" "$J" &&
  grep -Eq "fault record, device [0-9]*:   submission [0-9]+ of [0-9]+, [0-9.]+ s before the line: vkQueueSubmit, .*: NOT finished: its timeline 0x[0-9a-f]+ read at 1, its signal to 2 not reached" "$J" &&
  echo "$run" | grep -Eq "running at the event: submission [0-9]+ of [0-9]+" &&
  echo "$run" | grep -q "1 dispatches" && echo "$run" | grep -q "writes memory" &&
  echo "$run" | grep -q "render target image $rt (64x64" &&
  echo "$run" | grep -Eq "bridge: [0-9]+ BC converter dispatch" && echo "$run" | grep -q "BC destination image 0x[0-9a-f]* (8x8" &&
  grep -q "fault lines on device [0-9]*: 2 in 1 burst(s), 1 fault record(s)" "$J" &&
  ! grep -q "loss record, device" "$J"
step $? "1 the job running at the driver's line is named ($(tail -1 "$work/job.out"))"
stop

# 2 no driver line
start none VKBRIDGE_FAKE_MISSING=bc
client "$out/faultrec_check" >"$work/none.out" 2>&1; r=$?
sleep 0.3
[ $r = 0 ] && ! grep -q "fault record" "$work/none.log" && ! grep -q "fault lines on device" "$work/none.log"
step $? "2 no driver line: no record ($(tail -1 "$work/none.out"))"
stop

# 3 our own tag
start own VKBRIDGE_FAKE_MISSING=bc "VKBRIDGE_TEST_DRIVER_LOG=3:vkbridge:$G925"
client "$out/faultrec_check" >"$work/own.out" 2>&1; r=$?
sleep 0.3
[ $r = 0 ] && ! grep -q "fault record" "$work/own.log"
step $? "3 the marker in the bridge's own tag: no record ($(tail -1 "$work/own.out"))"
stop

# 4 bounded
start many VKBRIDGE_TEST_FAULT_BURST_MS=0 "VKBRIDGE_TEST_DRIVER_LOG=1-20:mali:$G925"
client "$out/lost_check" 20 0 0 cb >"$work/many.out" 2>&1
sleep 1
nrec=$(grep -c "fault record, device [0-9]* (pid" "$work/many.log")
[ "$nrec" = 8 ] && [ "$(grep -c "fault records: 8 written this run, no more" "$work/many.log")" = 1 ] && kill -0 $srv 2>/dev/null
step $? "4 bounded: $nrec records for 20 bursts, then one line: $(grep -m1 'fault records: ' "$work/many.log" | sed 's/.*vkbridge-server . //')"
stop

# 5 the MediaTek marker, the program name as the tag
start mtk VKBRIDGE_FAKE_MISSING=bc "VKBRIDGE_TEST_DRIVER_LOG=3:libvkbridge_server.so:[MTK_SUPPRESS_DEVICE_LOST] broadcast_queues_reinitialize by vkQueueSubmit2KHR ... tag as needs_reinitialization (imitated)"
client "$out/faultrec_check" >"$work/mtk.out" 2>&1; r=$?
sleep 0.5
[ $r = 0 ] && grep -q "fault record, device [0-9]* (pid [0-9]*, faultrec_check): the driver logged a GPU fault .*MTK_SUPPRESS_DEVICE_LOST" "$work/mtk.log" &&
  rec mtk | grep -q "running at the event: submission"
step $? "5 the MediaTek marker: a record ($(tail -1 "$work/mtk.out")): $(rec mtk | grep -m1 'running at' | cut -c1-160)"
stop

# 6 a process-wide line (no device's call on its thread)
start other VKBRIDGE_FAKE_MISSING=bc VKBRIDGE_TEST_DRIVER_LOG_OTHER=1 "VKBRIDGE_TEST_DRIVER_LOG=2:mali:$G925"
client "$out/faultrec_check" >"$work/other.out" 2>&1; r=$?
sleep 0.5
O=$work/other.log
hl=$(grep -m1 -o "fault line (tag mali) .*" "$O")
[ $r = 0 ] && [ "$(grep -c 'fault line (tag mali) ' "$O")" = 1 ] && echo "$hl" | grep -q "process-wide" &&
  echo "$hl" | grep -Eq "device [0-9]+ \(pid [0-9]+, faultrec_check\)" &&
  grep -q "fault record, device [0-9]* (pid [0-9]*, faultrec_check): .*process-wide driver line: this device may not be the one that faulted" "$O" &&
  ! grep -q "process-wide" "$J"
step $? "6 a process-wide line: ${hl:-no 'fault line' line} ($(tail -1 "$work/other.out"))"
stop

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; fi
[ $fails = 0 ]
