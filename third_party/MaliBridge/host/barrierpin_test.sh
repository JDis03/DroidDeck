#!/bin/bash
# Arm's r49p1 driver (Mali-G925) runs some vkCmdPipelineBarrier2 inside the later vkQueueSubmit2, through a copy of the
# VkDependencyInfo whose array pointers are the caller's (server_barrierpin.c): the arrays of the server's replay, which the next
# requests overwrite and a connection's end frees (the quit-time 'CONTAINED driver crash ... in vkQueueSubmit2 (a request of an
# asynchronous batch)' of RE8 / Lies of P / Elden Ring / Bright Memory). VKBRIDGE_TEST_DEFER_BARRIER2=1 imitates the driver on
# lavapipe: at each submit it reads every barrier of the command buffer again and counts the ones whose arrays changed.
# VKBRIDGE_TEST_DEFER_BARRIER2=all defers in every command buffer, =1 only in those begun with SIMULTANEOUS_USE (as Arm's driver).
# The fix (2026-11-26, EXITRE): the replay decodes those commands into storage its command buffer owns (server_barrierpin.c, the
# barrier store), not the connection's arena; no copy. The old pin's switch VKBRIDGE_BARRIER_PIN means nothing any more (=0 is given
# below on purpose: the store is not the pin); VKBRIDGE_BARRIER_STORE=0 is the A/B arm with the bug.
# barrierpin_check records two barrier-only command buffers (different barriers, SIMULTANEOUS_USE) and submits both, 20 frames:
#   1  the imitation is on and read barriers at submits (40 or more);
#   2  no barrier's arrays changed by its submit (VKBRIDGE_BARRIER_PIN=0: the store, not a copy);
#   3  the program ran to its end (20 frames, vkDeviceWaitIdle 0) and nothing was contained;
#   4  the store's line names what it held when the device went;
#   5  VKBRIDGE_BARRIER_STORE=0 (the A/B arm: the replay's own arrays, as before): the imitation sees changed arrays.
# "barrierpin_check events" records vkCmdSetEvent2 + vkCmdWaitEvents2 instead (Arm's driver defers those too: r44p1 and r49p1 keep the
# caller's VkDependencyInfo pointer for vkCmdSetEvent2, a copy of the struct whose arrays stay the caller's for vkCmdWaitEvents2):
#   6  with the store, the imitation read 80 or more at submits and none changed; the program ran its 20 frames;
#   7  without it (VKBRIDGE_BARRIER_STORE=0) the imitation sees changed ones.
# "nosimul" (command buffers begun without SIMULTANEOUS_USE, which Arm's driver runs at once):
#   8  the imitation deferred none and the store took none of them (they decode into the connection's arena, as before);
#   9  VKBRIDGE_TEST_DEFER_BARRIER2=all + VKBRIDGE_BARRIER_STORE=all: every command buffer's barriers kept, none changed.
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
  env VKBRIDGE_PROBE=0 "$@" VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
run() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/barrierpin_check" "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
counts() { grep -m1 -o 'test: defer_barrier2: device [0-9]*: [0-9]* barrier(s) read at a submit, [0-9]* with arrays changed' "$1"; }
read_n() { counts "$1" | sed -E 's/.*: ([0-9]+) barrier\(s\) read.*/\1/'; }
chg_n() { counts "$1" | sed -E 's/.*, ([0-9]+) with arrays changed/\1/'; }

start pin VKBRIDGE_TEST_DEFER_BARRIER2=1 VKBRIDGE_BARRIER_PIN=0
run >"$work/pin.out" 2>&1
if grep -q "^SKIP" "$work/pin.out"; then grep -m1 "^SKIP" "$work/pin.out"; exit 0; fi
sleep 0.5; stop
r=$(read_n "$work/pin.log"); c=$(chg_n "$work/pin.log")
[ "${r:-0}" -ge 40 ]
step $? "1 the imitation read ${r:-no} barrier(s) at submits ($(counts "$work/pin.log" | cut -c1-110))"
[ -n "$c" ] && [ "$c" = 0 ]
step $? "2 with the store, ${c:-?} barrier(s) read other arrays at their submit (want 0)"
grep -q 'DONE frames 20 vkDeviceWaitIdle 0' "$work/pin.out" && ! grep -q 'CONTAINED driver crash' "$work/pin.log"
step $? "3 the program ran its 20 frames ($(tail -1 "$work/pin.out"))"
grep -q 'barrier_store: device [0-9]*: [1-9][0-9]* recording(s)' "$work/pin.log"
step $? "4 the store's line ($(grep -m1 -o 'barrier_store: device [0-9]*: .*' "$work/pin.log" | cut -c1-160))"

start off VKBRIDGE_TEST_DEFER_BARRIER2=1 VKBRIDGE_BARRIER_STORE=0
run >"$work/off.out" 2>&1
sleep 0.5; stop
c=$(chg_n "$work/off.log")
[ "${c:-0}" -gt 0 ]
step $? "5 without the store the imitation saw ${c:-no} barrier(s) read other arrays at their submit (the bug; want > 0)"
start evpin VKBRIDGE_TEST_DEFER_BARRIER2=1 VKBRIDGE_BARRIER_PIN=0
run events >"$work/evpin.out" 2>&1
sleep 0.5; stop
r=$(read_n "$work/evpin.log"); c=$(chg_n "$work/evpin.log")
[ "${r:-0}" -ge 80 ] && [ -n "$c" ] && [ "$c" = 0 ] && grep -q 'DONE frames 20 vkDeviceWaitIdle 0' "$work/evpin.out" && ! grep -q 'CONTAINED driver crash' "$work/evpin.log"
step $? "6 events, with the store: ${r:-no} read at submits, ${c:-?} read other memory (want >= 80 and 0; $(tail -1 "$work/evpin.out"))"

start evoff VKBRIDGE_TEST_DEFER_BARRIER2=1 VKBRIDGE_BARRIER_STORE=0
run events >"$work/evoff.out" 2>&1
sleep 0.5; stop
c=$(chg_n "$work/evoff.log")
[ "${c:-0}" -gt 0 ]
step $? "7 events, without the store the imitation saw ${c:-no} read other memory at their submit (the bug; want > 0)"

start ns VKBRIDGE_TEST_DEFER_BARRIER2=1
run nosimul >"$work/ns.out" 2>&1
sleep 0.5; stop
r=$(read_n "$work/ns.log")
[ "${r:-x}" = 0 ] && grep -q 'DONE frames 20 vkDeviceWaitIdle 0' "$work/ns.out" && ! grep -q 'barrier_store: device [0-9]*: [1-9][0-9]* recording(s)' "$work/ns.log"
step $? "8 nosimul: the imitation deferred ${r:-?} (want 0), the store took $(grep -m1 -o 'barrier_store: device [0-9]*: [0-9]* recording(s)' "$work/ns.log" || echo none) ($(tail -1 "$work/ns.out"))"

start all VKBRIDGE_TEST_DEFER_BARRIER2=all VKBRIDGE_BARRIER_STORE=all VKBRIDGE_BARRIER_PIN=0
run nosimul >"$work/all.out" 2>&1
sleep 0.5; stop
r=$(read_n "$work/all.log"); c=$(chg_n "$work/all.log")
[ "${r:-0}" -ge 40 ] && [ -n "$c" ] && [ "$c" = 0 ] && grep -q 'DONE frames 20 vkDeviceWaitIdle 0' "$work/all.out"
step $? "9 =all, nosimul: ${r:-no} read at submits, ${c:-?} read other arrays (want >= 40 and 0; $(tail -1 "$work/all.out"))"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
