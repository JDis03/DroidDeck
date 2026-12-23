#!/bin/bash
# Which killer ended the server (player logs, Xiaomi HyperOS MT6899: '== killed by the system while the session ran,
# with memory low'; the app lived, so not Android's lmkd; /proc/vmstat, PSI and every cgroup file are closed to the app, so the
# kernel's OOM count was 'not readable here'). What an app CAN read is each of its own processes' oom_score and oom_score_adj. The
# kernel's OOM killer takes the highest oom_score; Android's and vendors' killers go by adj. So the server now says, while memory is
# low, its own score and its clients' (server_heapkind.c), and every mem: line ends with its own score/adj: a server killed while a
# client with a higher score lived was not taken by the kernel's OOM killer.
#   1  memory low, client at adj 900 (Steam's launch wrapper raises games to 900): an 'oom scores' line names the server's score
#      and adj and 'heapkind_check(pid N) S (adj 900)' with S above the server's, and says the client is the highest;
#   2  every mem: line ends with '| oom S/A' (the server's own score/adj);
#   3  memory plenty: no 'oom scores' line.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-oomscore-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> [env...]
  local d=$work/$1; shift; stop; rm -f "$sock"; mkdir -p "$d/c"; log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_HEAPKIND "$@" \
      VKBRIDGE_PROBE=0 VKBRIDGE_MEMKIND_S=5 VKBRIDGE_TEST_HEAPKIND_GROW=layout:24 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
check() { timeout 60 sh -c 'echo 900 > /proc/self/oom_score_adj && exec "$0" 12' "$out/heapkind_check" >$work/$1.out 2>&1; rc=$?; pid=$(sed -n 's/^pid //p' $work/$1.out); stop; }

start low VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=500
check low
o=$(grep -o "oom scores.*" "$log" | head -1)
ss=$(echo "$o" | sed -n 's/.*: server \([0-9]*\) (adj -\{0,1\}[0-9]*).*/\1/p')
cs=$(echo "$o" | sed -n "s/.*heapkind_check(pid $pid) \([0-9]*\) (adj 900).*/\1/p")
[ $rc = 0 ] && [ -n "$ss" ] && [ -n "$cs" ] && [ "$cs" -gt "$ss" ] && echo "$o" | grep -q "highest: heapkind_check(pid $pid)"
step $? "1 memory low: ${o:-no oom scores line} (server ${ss:-?}, client ${cs:-?}, exit $rc)"
m=$(grep -c "mem: rss .*| oom [0-9]*/-\{0,1\}[0-9]*$" "$log"); t=$(grep -c "mem: rss" "$log")
[ "$t" -ge 1 ] && [ "$m" = "$t" ]
step $? "2 every mem: line ends with the server's oom score/adj ($m of $t): $(grep -o '| oom [0-9/-]*$' "$log" | tail -1)"

start plenty VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_FAKE_MEMAVAIL_MB=6000
check plenty
! grep -q "oom scores" "$log" && [ $rc = 0 ]
step $? "3 memory plenty: no oom scores line ($(grep -c 'oom scores' "$log"))"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
