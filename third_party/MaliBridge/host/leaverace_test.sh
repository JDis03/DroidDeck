#!/bin/bash
# Two connections of one client process end together (the startup vulkaninfo of a device log: the server aborted with
# "FORTIFY: pthread_mutex_lock called on a destroyed mutex" on a connection thread, 12 ms after "client process N gone"):
# proc_leave let a connection that was not the last go from procs_lock and only then took the process record's olock,
# while the last one destroyed that record. The server with VKBRIDGE_TEST_LEAVE_DELAY_MS=400 (the not-last connection waits
# in that window) and VKBRIDGE_TEST_POISON_FREED_PROC=1 (the record is kept, overwritten with 0xA5):
#   1  leftproc_check twoconn exits with both connections open: "client process N gone" is logged
#   2  the server is alive 1.5 s after the delay, with no crash line and no "destroyed mutex" abort
#   3  a later program still works (a second twoconn run is served, its process gone line too)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$work"/*.sock; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
sock=$work/s.sock
log=$work/s.log
env VKBRIDGE_PROBE=0 VKBRIDGE_TEST_LEAVE_DELAY_MS=400 VKBRIDGE_TEST_POISON_FREED_PROC=1 \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c" >"$work/srv.out" 2>&1 &
srv=$!
for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
run() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/leftproc_check" twoconn; }
alive() { kill -0 $srv 2>/dev/null && ! grep -q "crashed with signal" "$log" && ! grep -q "destroyed mutex" "$work/srv.out" "$log"; }

run >"$work/c1.out" 2>&1; r=$?
p1=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/c1.out")
for _ in $(seq 50); do grep -q "client process $p1 gone" "$log" && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
[ $r = 0 ] && grep -q "client process $p1 gone" "$log"
step $? "1 twoconn: pid ${p1:-?} ended with two connections, 'gone' logged (client exit $r: $(tail -1 "$work/c1.out"))"
sleep 1.5
alive
step $? "2 the server lives 1.5 s after the delayed leave: $(grep -m1 -o 'crashed with signal.*' "$log" | cut -c1-100)$(grep -m1 'destroyed mutex' "$work/srv.out" | cut -c1-120)"
kill -0 $srv 2>/dev/null && run >"$work/c2.out" 2>&1; r=$?
p2=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/c2.out")
for _ in $(seq 50); do grep -q "client process $p2 gone" "$log" && break; sleep 0.1; done
[ $r = 0 ] && grep -q "client process $p2 gone" "$log" && alive
step $? "3 a later program (pid ${p2:-?}) is served and gone (exit $r)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
