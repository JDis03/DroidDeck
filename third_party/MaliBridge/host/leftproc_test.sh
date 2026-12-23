#!/bin/bash
# a player log (0.5.6): a driver fault in vkEndCommandBuffer was contained and the device stopped; at the program's
# exit the device was 'left as it is' (registered, never touched again), and the program's process record was
# freed. 7 s later the server died (signal 11 in the pipeline-cache saver): the saver reached that device's dirty
# cache, found the device lost and read the pid for its line through the freed record. A device left alive for a
# sync-fd export still in the driver is kept the same way, and its saves read the record too.
# The server with VKBRIDGE_PCACHE_SAVE_S=5 (the saver every 5 s, not 10) and VKBRIDGE_TEST_POISON_FREED_PROC=1
# (a freed record is overwritten with 0xA5, so a read of it shows on the host).
#   1  stopped: the device is stopped by the contained fault, the program exits without destroying it, the
#      device is left as it is;
#   2  stopped: the saver reaches its cache after the exit: its line names the program's pid; the server lives
#      3 s after the line and has no crash line;
#   3  syncfd: a sync-fd export held in the driver (VKBRIDGE_TEST_SYNCFD_HOLD_MS=9000, VKBRIDGE_SYNCFD_EXPORT_MS=300)
#      past the device's end: the device is left alive at the program's exit, and its instance with it (destroyed,
#      its table was freed under the device's t->parent and the driver's instance under the driver's device);
#   4  syncfd: the saver saves its cache after the exit, the held export returns, the server lives and has no
#      crash line.
#   5  stoppedmem: a stopped device with 128 MB of memory, its program gone: within 12 s of the exit the server's memory
#      line no longer counts it (live down by >= 120 MB from its last line before the exit, the pid gone from 'pids'),
# and one line says what was given back (11-21: a Mali-G925 tablet kept a crashed Elden Ring's 2.45 GB
# while RE8 played; player logs kept 96-460 MB of a stopped device for the rest of their session);
#   6  plain: a later program on that server makes its pipeline, the server lives;
#   7  stoppedmem with VKBRIDGE_TEST_RECLAIM_HANG=1 (the driver never returns from the give-back): one line says the
#      device's memory is left with the driver, and a later program still works within 15 s (nothing waits on it).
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
  env VKBRIDGE_PROBE=0 VKBRIDGE_PCACHE_SAVE_S=5 VKBRIDGE_TEST_POISON_FREED_PROC=1 "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
run() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout ${T:-60} "$out/leftproc_check" "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
alive() { kill -0 $srv 2>/dev/null && ! grep -q "crashed with signal" "$1"; }

# 1-2 stopped
start stopped VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkEndCommandBuffer
run stopped >"$work/stopped.out" 2>&1; r=$?
pid=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/stopped.out")
log=$work/stopped.log
for _ in $(seq 30); do grep -q "client process $pid gone" "$log" && break; sleep 0.1; done
dev=$(grep -m1 -o "CONTAINED driver crash: .* on device [0-9]*" "$log" | sed 's/.* on device //')
[ $r = 0 ] && [ -n "$dev" ] && grep -q "process $pid exited without destroying device $dev, which is left as it is" "$log"
step $? "1 stopped: device ${dev:-?} of pid ${pid:-?} left as it is at the exit (exit $r: $(tail -1 "$work/stopped.out"))"
for _ in $(seq 120); do grep -q "not saved in the background: the device was lost" "$log" && break; alive "$log" || break; sleep 0.1; done
sleep 3
line=$(grep -m1 "not saved in the background: the device was lost" "$log" | sed 's/.*vkbridge-server [A-Z] //')
alive "$log" && echo "$line" | grep -q "^device $dev (pid $pid): pipeline cache "
step $? "2 stopped: the saver's line after the exit names pid $pid, the server lives 3 s on: ${line:0:120}$(grep -m1 -o 'crashed with signal.*' "$log" | cut -c1-120)"
stop

# 3-4 syncfd
start syncfd VKBRIDGE_SYNCFD_EXPORT_MS=300 VKBRIDGE_TEST_SYNCFD_HOLD_MS=9000
run syncfd >"$work/syncfd.out" 2>&1; r=$?
pid=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/syncfd.out")
log=$work/syncfd.log
for _ in $(seq 60); do grep -q "client process $pid gone" "$log" && break; sleep 0.1; done
[ $r = 0 ] && grep -q "process $pid exited without destroying device [0-9]*, which is left alive (a sync-fd export in the driver)" "$log" &&
  grep -q "process $pid exited without destroying instance [0-9]*, which is left alive (a device of it is left alive)" "$log" &&
  ! grep -q "process $pid exited without destroying instance [0-9]*; cleaning up" "$log"
step $? "3 syncfd: the device of pid ${pid:-?} and its instance left alive at the exit (exit $r: $(tail -1 "$work/syncfd.out"); $(grep -m1 -o "without destroying instance [0-9]*[;,][^(]*" "$log"))"
gone=$(grep -n "client process $pid gone" "$log" | head -1 | cut -d: -f1)
for _ in $(seq 120); do
  [ -n "$gone" ] && tail -n +"$gone" "$log" | grep -q "saved .*in the background" && break; alive "$log" || break; sleep 0.1
done
for _ in $(seq 100); do grep -q "sync-fd export: the driver's vkGetSemaphoreFdKHR returned after" "$log" && break; alive "$log" || break; sleep 0.1; done
sleep 1
alive "$log" && [ -n "$gone" ] && tail -n +"$gone" "$log" | grep -q "saved .*in the background" &&
  grep -q "sync-fd export: the driver's vkGetSemaphoreFdKHR returned after" "$log"
step $? "4 syncfd: the left device's cache saved after the exit, the held export back, the server lives: $([ -n "$gone" ] && tail -n +"$gone" "$log" | grep -m1 -o 'saved .*in the background.*' | cut -c1-100)$(grep -m1 -o 'crashed with signal.*' "$log" | cut -c1-120)"
stop

# 5-7 stoppedmem
ts() { sed -n "${2}p" "$1" | cut -c1-12 | awk -F'[:.]' '{print ($1*3600+$2*60+$3)*1000+$4}'; }
livemb() { sed -n "${2}p" "$1" | grep -o '| live [0-9]*M' | grep -o '[0-9]*'; }
start mem VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkEndCommandBuffer
log=$work/mem.log
run stoppedmem >"$work/mem.out" 2>&1; r=$?
pid=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/mem.out")
for _ in $(seq 30); do grep -q "client process $pid gone" "$log" && break; sleep 0.1; done
gone=$(grep -n -m1 "client process $pid gone" "$log" | cut -d: -f1)
for _ in $(seq 60); do [ -n "$gone" ] && [ "$(tail -n +"$gone" "$log" | grep -c ' mem: rss ')" -ge 1 ] && break; alive "$log" || break; sleep 0.1; done
before=$(head -n "${gone:-1}" "$log" | grep -n ' mem: rss ' | grep "| pids.* $pid:" | tail -1 | cut -d: -f1)
bmb=$([ -n "$before" ] && livemb "$log" "$before")
t0=$([ -n "$gone" ] && ts "$log" "$gone")
amb= aln=
for _ in $(seq 140); do
  for n in $([ -n "$gone" ] && tail -n +"$gone" "$log" | grep -n ' mem: rss ' | cut -d: -f1); do
    ln=$((gone + n - 1)); t=$(ts "$log" $ln); [ $((t - t0)) -gt 12000 ] && break
    if ! sed -n "${ln}p" "$log" | grep -q " $pid:[0-9]*M"; then amb=$(livemb "$log" $ln); aln=$ln; break; fi
  done
  [ -n "$aln" ] && break; alive "$log" || break; sleep 0.1
done
[ $r = 0 ] && [ -n "$bmb" ] && [ -n "$amb" ] && [ $((bmb - amb)) -ge 120 ] && grep -q "device [0-9]* (pid $pid, stopped after a driver fault): [0-9]* MB of its memory given back" "$log"
step $? "5 stoppedmem: the stopped device's 128 MB given back after the exit: live ${bmb:-?}M before -> ${amb:-?}M after (exit $r: $(tail -1 "$work/mem.out")); $(grep -m1 -o "device [0-9]* (pid $pid, stopped[^;]*" "$log" | cut -c1-140)"
run plain >"$work/plain.out" 2>&1; r=$?
alive "$log" && [ $r = 0 ]
step $? "6 plain: a later program on that server works, the server lives (exit $r: $(tail -1 "$work/plain.out"))"
stop
start hang VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkEndCommandBuffer VKBRIDGE_TEST_RECLAIM_HANG=1
log=$work/hang.log
run stoppedmem >"$work/hang.out" 2>&1
pid=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/hang.out")
for _ in $(seq 150); do grep -q "device [0-9]* (pid $pid, stopped after a driver fault): its memory is left with the driver" "$log" && break; alive "$log" || break; sleep 0.1; done
T=15 run plain >"$work/hang2.out" 2>&1; r=$?
alive "$log" && [ $r = 0 ] && grep -q "device [0-9]* (pid $pid, stopped after a driver fault): its memory is left with the driver" "$log"
step $? "7 hang: a give-back stuck in the driver is left there, a later program works (exit $r: $(tail -1 "$work/hang2.out")); $(grep -m1 -o "device [0-9]* (pid $pid, stopped[^;]*" "$log" | cut -c1-140)"
stop

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; [ -n "$KEEP" ] || for f in "$work"/*.log; do echo "--- $f"; grep -E " E | W " "$f" | tail -8; done; fi
[ $fails = 0 ]
