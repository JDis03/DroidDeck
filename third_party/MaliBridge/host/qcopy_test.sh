#!/bin/bash
# A player log (Redmi 24094RAD4G, PowerVR B-Series BXM-8-256, Steam's web helper through zink, menus on the GPU): six
# 'CONTAINED driver crash: signal 11 (address 0x0) in vkCmdCopyQueryPoolResults (command N of N+4 ...)', right after
# vkCmdWriteTimestamp vkCmdEndRendering, and the line could not say what the copy was given. Now, on PowerVR, a replayed
# copy is checked against the pool and buffer the driver made (server_qcopy.c): one the spec does not allow (queries past
# the pool, bytes past the buffer, a NULL or unknown pool or buffer) is left out with a line naming the argument, and the
# crash line of a copy that still faults names the pool, queries, buffer, offset, stride and flags.
# VKBRIDGE_DESTROY_CHILDREN=1 takes the PowerVR path on the host's GPU; VKBRIDGE_TEST_CRASH_CMD=vkCmdCopyQueryPoolResults
# VKBRIDGE_TEST_CRASH_ONCE=1: a client's replayed copy reads 0x0 at the driver boundary (server_crashctx.c).
#   1  the server lives and says it contained the fault in vkCmdCopyQueryPoolResults; the program sees its device lost;
#   2  the crash line says 'query copy: pool 0x... (timestamp, 4 queries), queries 0..1, to buffer 0x... (32 bytes) at offset 0, stride 8, flags 0x3';
#   3  the check is on ('query copies checked before the driver'); then two copies the spec does not allow are left out,
#      each line naming its argument, and the valid copy in the same command buffer gives its timestamps (never run
#      unless the check said it is on: those copies would read and write past the pool and buffer on the host's GPU);
#   4  A/B: VKBRIDGE_QCOPY_GUARD=0 - the same fault, no 'query copy:' line, no check line;
#   5  not PowerVR (no VKBRIDGE_DESTROY_CHILDREN): no check line, a valid copy goes on;
#   6  with the check on, a valid copy goes on and nothing is left out.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$work"/*.sock; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
start() {
  local name=$1; shift
  sock=$work/$name.sock
  env VKBRIDGE_PROBE=0 "$@" VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
run() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout ${T:-60} "$out/qcopy_check" "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
crash="VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkCmdCopyQueryPoolResults"
pvr="VKBRIDGE_DESTROY_CHILDREN=1"
on='query copies checked before the driver'

start rec $pvr $crash
run lost >"$work/lost.out" 2>&1; r=$?
sleep 0.3
line=$(grep -m1 'CONTAINED driver crash: .* in vkCmdCopyQueryPoolResults' "$work/rec.log" | sed 's/.*vkbridge-server E //')
kill -0 $srv 2>/dev/null && [ -n "$line" ] && ! grep -q 'crashed with signal' "$work/rec.log" && [ $r = 0 ]
step $? "1 contained, device lost (exit $r): ${line:0:160}; $(tail -1 "$work/lost.out")"
d=$(grep -m1 'query copy: pool' "$work/rec.log" | sed 's/.*vkbridge-server E *//')
echo "$d" | grep -q 'query copy: pool 0x[0-9a-f]* (timestamp, 4 queries), queries 0\.\.1, to buffer 0x[0-9a-f]* (32 bytes) at offset 0, stride 8, flags 0x3'
step $? "2 the copy is described: ${d:-none}"
stop

start bad $pvr
run ok >"$work/pre.out" 2>&1
sleep 0.2
if grep -q "$on" "$work/bad.log"; then
  run bad >"$work/bad.out" 2>&1; r=$?
  sleep 0.2
  grep -q "query copy not passed to the driver.*queries 3\.\.4 past the pool's 4" "$work/bad.log" &&
    grep -q "query copy not passed to the driver.*bytes 24\.\.40 past the buffer's 32" "$work/bad.log" &&
    ! grep -q 'CONTAINED driver crash' "$work/bad.log" && [ $r = 0 ]
  step $? "3 left out, the valid one goes on (exit $r): $(grep 'query copy not passed' "$work/bad.log" | sed 's/.*vkbridge-server [A-Z] *//' | cut -c1-150 | tr '\n' '|') $(tail -1 "$work/bad.out")"
else
  step 1 "3 the check is not on ('$on' not in the log): the copies the spec does not allow were not sent"
fi
stop

start off $pvr $crash VKBRIDGE_QCOPY_GUARD=0
run lost >"$work/off.out" 2>&1
sleep 0.3
grep -q 'CONTAINED driver crash: .* in vkCmdCopyQueryPoolResults' "$work/off.log" && ! grep -q 'query copy: pool' "$work/off.log" &&
  ! grep -q "$on" "$work/off.log"
step $? "4 VKBRIDGE_QCOPY_GUARD=0: contained, no copy line ($(grep -c 'query cop' "$work/off.log") lines)"
stop

start radv
run ok >"$work/radv.out" 2>&1; r=$?
! grep -q "$on" "$work/radv.log" && ! grep -q 'CONTAINED driver crash' "$work/radv.log" && [ $r = 0 ]
step $? "5 not PowerVR: no check, a valid copy goes on: $(tail -1 "$work/radv.out")"
stop

start ok $pvr
run ok >"$work/ok.out" 2>&1; r=$?
grep -q "$on" "$work/ok.log" && ! grep -q 'query copy not passed' "$work/ok.log" && ! grep -q 'CONTAINED driver crash' "$work/ok.log" && [ $r = 0 ]
step $? "6 the check on, a valid copy goes on, nothing left out: $(tail -1 "$work/ok.out")"
stop

[ $fails = 0 ] && echo "OK: qcopy_test $steps steps" || { echo "FAILED: qcopy_test $fails of $steps"; }
[ $fails = 0 ]
