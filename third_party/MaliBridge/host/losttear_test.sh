#!/bin/bash
# A player log (Mali-G2-Ultra, public v0.5.6, Steam's web helper): the driver answered a submission VK_ERROR_DEVICE_LOST,
# the program exited 30 s later without destroying its device, and the server's clean-up (server_conn.c device_cleanup:
# what it left, then the driver's vkDestroyDevice) faulted inside libGLES_mali.so - 'crashed with signal 11 ... in (no
# Vulkan call)', the one server and every program with it (Steam, gamescope: the session ended). A second player's
# server died on the same server frames (another G2-Ultra driver build). A client's own calls run under the crash guard;
# this clean-up ran outside it.
# VKBRIDGE_TEST_LOST=3:destroy (server_lost.c): lost_check's 3rd submission loses its device (imitated) and the
# imitated driver's vkDestroyDevice of that device faults; lost_check "leave" exits at the loss without destroying.
#   1  the server lives through the clean-up, says the lost device's teardown faulted and was contained, and that
#      the device and its instance are left; no 'crashed with signal';
#   2  another program (vkbridge-smoke) then works on the same server;
#   3  A/B: with VKBRIDGE_LOST_TEARDOWN_GUARD=0 the same exit takes the server down with the player log's fingerprint
#      (signal 11 in (no Vulkan call), after 'destroyed before the device' / 'cleaning up');
#   4  control: a lost device whose driver destroys it fine (no :destroy) is destroyed as before (its 'cleaning up'
#      line, no teardown fault line, nothing left), the server lives;
#   5  control: a device that was never lost is cleaned up as before (no teardown fault line);
#   6  the program destroys its lost device ITSELF (lost_check "exit": vkDestroyDevice, vkDestroyInstance, then its end):
#      the handler's teardown faults the same way (imitated), is contained, the instance is left, the server lives;
#   7  another program then works on the same server.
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
client() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
gone() { for _ in $(seq 30); do kill -0 $srv 2>/dev/null || return 0; sleep 0.1; done; return 1; }
# the clean-up of the client's process: wait for its 'client process ... gone' line (or the server's end)
settle() { for _ in $(seq 50); do grep -q "client process [0-9]* gone" "$1" && return 0; kill -0 $srv 2>/dev/null || return 0; sleep 0.1; done; return 1; }

start tear VKBRIDGE_TEST_LOST=3:destroy
client "$out/lost_check" 20 4 300 leave >"$work/tear.out" 2>&1
settle "$work/tear.log"; sleep 0.3
alive=1; kill -0 $srv 2>/dev/null || alive=0
[ $alive = 1 ] && ! grep -q "crashed with signal" "$work/tear.log" &&
  grep -q "is lost (vkQueueSubmit returned VK_ERROR_DEVICE_LOST)" "$work/tear.log" &&
  grep -q "the imitated driver's vkDestroyDevice of a lost device faults" "$work/tear.log" &&
  grep -q "device [0-9]* (lost, pid [0-9]*): its teardown in the driver faulted (signal 11) and was contained" "$work/tear.log" &&
  grep -q "instance [0-9]* is left as it is (a lost device of it faulted in its teardown)" "$work/tear.log"
step $? "1 server alive after the lost device's teardown faulted ($(tail -1 "$work/tear.out")): $(grep -m1 'its teardown in the driver faulted' "$work/tear.log" | sed 's/.*vkbridge-server E //' | cut -c1-140)"
if [ $alive = 1 ]; then
  client "$out/vkbridge-smoke" >"$work/tear.smoke" 2>&1
  step $? "2 another program works after it ($(tail -1 "$work/tear.smoke"))"
  stop
else
  step 1 "2 another program works after it (the server is gone: $(grep -m1 'crashed with signal' "$work/tear.log" | sed 's/.*E //' | cut -c1-120))"
  srv=
fi

start noguard VKBRIDGE_TEST_LOST=3:destroy VKBRIDGE_LOST_TEARDOWN_GUARD=0
client "$out/lost_check" 20 4 300 leave >"$work/noguard.out" 2>&1
gone; dead=$?
line=$(grep -m1 "crashed with signal" "$work/noguard.log")
[ $dead = 0 ] && echo "$line" | grep -q "signal 11 .* in (no Vulkan call)" && grep -q "exited without destroying device [0-9]*; cleaning up" "$work/noguard.log"
step $? "3 A/B: without the guard the server dies as in the player log: ${line#*E }"
srv=

start plainlost VKBRIDGE_TEST_LOST=3
client "$out/lost_check" 20 4 300 leave >"$work/plainlost.out" 2>&1
settle "$work/plainlost.log"; sleep 0.3
kill -0 $srv 2>/dev/null && ! grep -q "crashed with signal" "$work/plainlost.log" &&
  grep -q "exited without destroying device [0-9]*; cleaning up" "$work/plainlost.log" &&
  ! grep -q "its teardown in the driver faulted" "$work/plainlost.log" && ! grep -q "is left as it is" "$work/plainlost.log"
step $? "4 control: a lost device the driver destroys fine is destroyed as before ($(grep -m1 'exited without destroying device' "$work/plainlost.log" | sed 's/.*vkbridge-server I //'))"
stop

start notlost
client "$out/lost_check" 20 4 300 leave >"$work/notlost.out" 2>&1
sleep 0.5
kill -0 $srv 2>/dev/null && ! grep -q "crashed with signal\|its teardown in the driver faulted\|is left as it is" "$work/notlost.log"
step $? "5 control: no loss, the server as before ($(tail -1 "$work/notlost.out" | cut -c1-80))"
stop

start own VKBRIDGE_TEST_LOST=3:destroy
client "$out/lost_check" 20 4 300 exit >"$work/own.out" 2>&1
settle "$work/own.log"; sleep 0.3
alive=1; kill -0 $srv 2>/dev/null || alive=0
[ $alive = 1 ] && ! grep -q "crashed with signal" "$work/own.log" &&
  grep -q "device [0-9]* (lost, pid [0-9]*): its teardown in the driver faulted (signal 11) and was contained" "$work/own.log" &&
  grep -q "instance [0-9]* is left as it is (a lost device of it faulted in its teardown)" "$work/own.log"
step $? "6 the program's own vkDestroyDevice of its lost device faults, contained ($(tail -1 "$work/own.out")): $(grep -m1 'left with the driver' "$work/own.log" | sed 's/.*vkbridge-server W //')"
if [ $alive = 1 ]; then
  client "$out/vkbridge-smoke" >"$work/own.smoke" 2>&1
  step $? "7 another program works after it ($(tail -1 "$work/own.smoke"))"
  stop
else
  step 1 "7 another program works after it (the server is gone: $(grep -m1 'crashed with signal' "$work/own.log" | sed 's/.*E //' | cut -c1-120))"
  srv=
fi

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; fi
[ $fails = 0 ]
