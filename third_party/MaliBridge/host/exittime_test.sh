#!/bin/bash
# The exit timing at a contained fault (EXITDIAG, G925 r49p1, 3 of 7 quits on 11-24 and 5 player uploads: a contained
# vkQueueSubmit2 fault in the game ~1 s after the player quit, while explorer.exe left and its device was cleaned up within 0-56 ms
# of the CONTAINED line; which came first was not known: the fault's account prints 30-95 ms after the signal). Diagnostic only.
# On lavapipe (the faults are on purpose), the server with VKBRIDGE_TEST_CRASH_CMD=vkQueueSubmit, VKBRIDGE_TEST_CRASH_ONCE=1:
#   1  a program (leftproc_check plain: never submits) exits without destroying its device, then another's submit faults:
#      the "fault timing" line after the CONTAINED line's account names the first one's pid with connection ended <= left <=
#      cleanup start <= cleanup end < 0 ms (all before the signal), and the signal's own clock time;
#   2  a program alive at the fault (plain, held) exits after it: an "exit timing vs the contained fault" line names it with
#      0 < left <= cleanup start <= cleanup end (after the signal); the faulting program's own exit gets one too;
#   3  the faulting program had an extra connection (a thread's) that closed ~6 s before its last one (LEFTPROC_EXTRA_CONN_S=6):
#      its own "exit timing" line names the last connection's end near the fault (within 1 s, after it) and says "an earlier
#      connection ended N s before" (N >= 5), never a connection end of minus several seconds as the only value;
#   4  a program still connected at the fault, whose first connection ended 6 s before a later one (LEFTPROC_EXTRA_CONN_S=6 and
#      _TWICE): the fault timing line names it with "an earlier connection ended N s before the last one; the last connection
#      ended" within 1 s before the fault and "N still open" (the main thread's connection too);
#   5  the server lives, no crash line.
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
  log=$work/$name.log
  env VKBRIDGE_PROBE=0 VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkQueueSubmit "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
run() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout ${T:-60} "$out/leftproc_check" "$@"; }
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
alive() { kill -0 $srv 2>/dev/null && ! grep -q "crashed with signal" "$log"; }
gone() { for _ in $(seq 50); do grep -q "client process $1 gone" "$log" && return 0; sleep 0.1; done; return 1; }
# ordered <a> <b> ...: each number <= the next (numbers with a sign, as the lines print them)
ordered() { awk 'BEGIN { for (i = 2; i < ARGC; i++) if (ARGV[i-1] + 0 > ARGV[i] + 0) exit 1; exit ARGC < 3 }' "$@"; }
# times <line> <pid>: "end left cl0 cl1" of that pid's entry in the line
times() { echo "$1" | grep -o "pid $2: \(an earlier connection ended [0-9.]* s before the last one; the last \)\?connection ended [-+0-9]* ms, left [-+0-9]* ms, cleanup [-+0-9]*\.\.[-+0-9]* ms" |
  sed 's/.*ended \([-+0-9]*\) ms, left \([-+0-9]*\) ms, cleanup \([-+0-9]*\)\.\.\([-+0-9]*\) ms/\1 \2 \3 \4/'; }

# 1
start before
run plain >"$work/plain1.out" 2>&1
p1=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/plain1.out")
gone "$p1"
run stopped >"$work/stop1.out" 2>&1; r=$?
p2=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/stop1.out")
gone "$p2"
c=$(grep -n -m1 "CONTAINED driver crash: .* in vkQueueSubmit" "$log" | cut -d: -f1)
ft=$(tail -n +"${c:-1}" "$log" | grep -m1 "vkbridge-server E   fault timing: " | sed 's/.*vkbridge-server [A-Z] //')
set -- $(times "$ft" "$p1")
[ -n "$c" ] && [ $r = 0 ] && echo "$ft" | grep -q "^  fault timing: the signal at [0-9][0-9]:[0-9][0-9]:[0-9][0-9]\.[0-9][0-9][0-9] (this line +[0-9]* ms)" &&
  [ $# = 4 ] && ordered "$1" "$2" "$3" "$4" -1
step $? "1 an exit before the fault: pid ${p1:-?} named with end<=left<=cleanup<0 ms ($*): ${ft:0:300}"
alive "$log"
step $? "1 the server lives, no crash line"
stop

# 2
start after
rm -f "$work/go"
LEFTPROC_HOLD_FILE=$work/go run plain >"$work/plain2.out" 2>&1 &
cp=$!
for _ in $(seq 300); do grep -q "^holding until" "$work/plain2.out" && break; sleep 0.1; done
p1=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/plain2.out")
run stopped >"$work/stop2.out" 2>&1; r=$?
p2=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/stop2.out")
gone "$p2"
sleep 0.2
touch "$work/go"
wait $cp
gone "$p1"
ft=$(grep -m1 "vkbridge-server E   fault timing: " "$log" | sed 's/.*vkbridge-server [A-Z] //')
et=$(grep -m1 "exit timing vs the contained fault on device [0-9]* (leftproc_check, pid $p2) at .*: .*pid $p1: " "$log" | sed 's/.*vkbridge-server [A-Z] //')
own=$(grep -m1 "exit timing vs the contained fault .*pid $p2: .*(the faulting program)" "$log" | sed 's/.*vkbridge-server [A-Z] //')
set -- $(times "$et" "$p1")
[ $r = 0 ] && [ $# = 4 ] && ordered 1 "$2" "$3" "$4" && echo "$ft" | grep -q "a connection ended\|none\|fault timing" && [ -n "$own" ]
step $? "2 an exit after the fault: pid ${p1:-?} with 0<left<=cleanup ($*): ${et:0:260} | own: ${own:0:200}"
alive "$log"
step $? "2 the server lives, no crash line"
stop

# 3 a faulting program whose first connection ended long before its last
start extra
T=90 LEFTPROC_EXTRA_CONN_S=6 run stopped >"$work/stop3.out" 2>&1; r=$?
p2=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/stop3.out")
gone "$p2"
own=$(grep -m1 "exit timing vs the contained fault .*pid $p2: .*(the faulting program)" "$log" | sed 's/.*vkbridge-server [A-Z] //')
set -- $(times "$own" "$p2")
early=$(echo "$own" | grep -o "an earlier connection ended [0-9.]* s before" | grep -o "[0-9.]* s" | cut -d' ' -f1)
[ $r = 0 ] && [ $# = 4 ] && [ -n "$early" ] && awk -v e="${early:-0}" -v a="${1:-0}" -v l="${2:-0}" 'BEGIN { exit !(e >= 5 && a >= -1000 && a <= l && l < 1000) }'
step $? "3 earlier connection ${early:-none} s before (want >= 5), last connection end ${1:-?} ms (want within 1 s of the fault): ${own:0:300}"
alive "$log"
step $? "3 the server lives, no crash line"
stop

# 4 still connected at the fault, with an early and a late connection end
start open
rm -f "$work/go"
LEFTPROC_EXTRA_CONN_S=6 LEFTPROC_EXTRA_CONN_TWICE=1 LEFTPROC_HOLD_FILE=$work/go T=90 run plain >"$work/plain4.out" 2>&1 &
cp=$!
for _ in $(seq 300); do grep -q "^holding until" "$work/plain4.out" && break; sleep 0.1; done
p1=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/plain4.out")
run stopped >"$work/stop4.out" 2>&1; r=$?
p2=$(sed -n 's/^pid \([0-9]*\)$/\1/p' "$work/stop4.out")
gone "$p2"
touch "$work/go"
wait $cp
ft=$(grep -m1 "vkbridge-server E   fault timing: " "$log" | sed 's/.*vkbridge-server [A-Z] //')
ent=$(echo "$ft" | grep -o "pid $p1: an earlier connection ended [0-9.]* s before the last one; the last connection ended [-+0-9]* ms, [0-9]* still open")
early=$(echo "$ent" | grep -o "ended [0-9.]* s before" | grep -o "[0-9.]* s" | cut -d' ' -f1)
last=$(echo "$ent" | sed 's/.*the last connection ended \([-+0-9]*\) ms.*/\1/')
[ $r = 0 ] && [ -n "$ent" ] && awk -v e="${early:-0}" -v l="${last:-0}" 'BEGIN { exit !(e >= 5 && l <= 0 && l >= -1500) }'
step $? "4 still-connected pid ${p1:-?}: earlier connection ${early:-none} s before (want >= 5), last end ${last:-?} ms (want -1500..0): ${ft:0:360}"
alive "$log"
step $? "4 the server lives, no crash line"
stop

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; [ -n "$KEEP" ] || for f in "$work"/*.log; do echo "--- $f"; grep -E "CONTAINED|timing|gone|exited" "$f" | tail -12; done; fi
[ $fails = 0 ]
