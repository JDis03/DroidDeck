#!/bin/bash
# A contained driver fault is charged to its device and counts toward the server's limit of contained faults
# (server_guard.c) while the device's program still runs. A device stopped after such a fault is never destroyed in the
# driver (it is left as it is, registered), so the release on the normal destroy path never ran for it: the charge stayed
# for the server's life, and enough short-lived programs that each crashed once used up the limit for everyone.
# One client per step, each on its own server with VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkEndCommandBuffer
# (its first End faults, contained: the device is stopped):
#   1  exit: the program exits without destroying the stopped device: its charge leaves the count, once;
#   2  device: the program destroys the stopped device, then its instance, then exits: the charge leaves the count at the
#      destroy, once (the exit's clean-up does not release it again);
#   3  instance: the program destroys its instance with the stopped device still alive, then exits: the charge leaves the
#      count at the instance's destroy, once.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$work"/*.sock; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

one() {
  local n=$1 name=$2 end=$3 why=$4
  local sock=$work/$name.sock log=$work/$name.log
  env VKBRIDGE_PROBE=0 VKBRIDGE_LEFT_RECLAIM=0 VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkEndCommandBuffer \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
  LEFTPROC_END=$end VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/leftproc_check" stopped \
      >"$work/$name.out" 2>&1
  local r=$?
  local pid; pid=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/$name.out")
  for _ in $(seq 50); do grep -q "client process $pid gone" "$log" && break; sleep 0.1; done
  sleep 0.5
  local dev; dev=$(grep -m1 -o "CONTAINED driver crash: .* on device [0-9]*" "$log" | sed 's/.* on device //')
  local rel; rel=$(grep -c "device $dev .*contained crash(es) no longer count" "$log")
  [ $r = 0 ] && [ -n "$dev" ] && [ "$rel" = 1 ] && grep -q "device $dev left as it is ($why)" "$log" && kill -0 $srv 2>/dev/null
  step $? "$n $name: device ${dev:-?} of pid ${pid:-?} (exit $r: $(tail -1 "$work/$name.out")); release lines: $rel: $(grep -m1 "no longer count" "$log" | sed 's/.*vkbridge-server [A-Z] //' | cut -c1-160)"
  kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
}

one 1 exit "" "its program ended"
one 2 device device "its program destroyed it"
one 3 instance instance "its program destroyed its instance"
if [ $fails = 0 ]; then echo "OK: chargeleft $steps steps"; else echo "FAILED: chargeleft $fails of $steps"; exit 1; fi
