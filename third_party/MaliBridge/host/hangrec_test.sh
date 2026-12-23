#!/bin/bash
# The hang record (server_lostlog.c vkb_ll_hang): a player log (Cyberpunk 2077 on a Mali-G720 r49p1 phone) had 6-9 GPU hangs of
# 7-14 s per launch (GROUP_ERROR_FATAL status 0x72) and nothing said which GPU job hung: MediaTek's driver hides the device loss and
# rebuilds its queues, so the loss record never ran, and the hang detector is off by default. A GPU wait the server makes that has
# waited 5 s or more now writes the loss record's lines as a "hang record" once per device per hang episode, with no setting.
# With a server of its own (lavapipe), hangdisp_check holds one compute dispatch behind a timeline the host signals 6 s later:
#   1  a semaphore wait (no timeout) that the driver blocks for 6 s: the record, naming the waited-for submission, its command
#      buffer's dispatch and the compute pipeline's stage hash (cs h-<hash of tests/hangdisp_comp.inc>);
#   2  the Mali driver's answer imitated (the wait failed with -3 every 20 ms, as the player's driver did at 5 s): the record is
#      written at 5 s, while the wait still goes on (before the wait_retry line of its end);
#   3  a fence wait: the record names the submission of that fence;
#   4  two held jobs 6 s apart in one launch: one hang episode, one record;
#   5  the session report (malibridge-report.md) lists the record's summary line with the hash;
#   6  no hang: a normal hangdisp_check run and wait_check's waits write no hang record;
#   7  VKBRIDGE_LOST_REPORT=0 (the records' off switch): none.
#   9  (a player log: Kena on a Mali-G1-Ultra, a timeline one value short for 85 s, no loss, nothing saying what the submission
#      waited for) the record of 2 names the waited-for submission's wait: the gate timeline, its value now (0, not reached) and that
#      nothing submitted signals it - a queue blocked on a wait-before-signal, told from a job that runs;
#  10  the submission signals a binary semaphore first and the timeline second (sig2): the record still finds it, and lists both.
# Prints one line per step and "OK: ..." / "FAILED: ..." last. KEEP=1 keeps the logs.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-hangrec-$$.sock
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= VKBRIDGE_QUERY_MIRROR=0 VKBRIDGE_SYNC_MIRROR=0
unset VKBRIDGE_HIDE_EXTS
hash=$(python3 -c '
import struct, re, sys
words = [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", open(sys.argv[1]).read())]
h = 0xcbf29ce484222325
for b in struct.pack("<%dI" % len(words), *words):
    h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
print("%016x" % h)' ../tests/hangdisp_comp.inc)

# start <name> KEY=VALUE... (the <cache dir>/env lines)
start() {
  local name=$1 cache=$work/c-$1; shift
  mkdir -p "$cache"
  printf '%s\n' "$@" > "$cache/env"
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_WAIT_FIX -u VKBRIDGE_HANG_DETECT \
      -u VKBRIDGE_FAULT_ARM -u VKBRIDGE_WAIT_FAKE_ERROR -u VKBRIDGE_WAIT_FAKE_RESULT -u VKBRIDGE_WAIT_RETRY_MS -u VKBRIDGE_WAIT_GRACE_S \
      -u VKBRIDGE_LOST_REPORT -u VKBRIDGE_REPORT -u VKBRIDGE_MODE -u VKBRIDGE_SKIP_SHADERS VKBRIDGE_PROBE=0 \
      VKBRIDGE_REPORT_DIR="$work/r-$name" VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      timeout 180 "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
stop() { sleep 0.5; kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; }
hd() { local name=$1; shift; timeout 120 "$out/hangdisp_check" "$@" >"$work/$name.out" 2>&1; }
recs() { grep -c "hang record, device [0-9]* (pid" "$work/$1.log"; }
show() { grep -E "hang record" "$work/$1.log" | sed 's/^[0-9:.]* vkbridge-server [A-Z]* //' | head -${2:-3} | cut -c1-260 | tr '\n' '|'; }
# the waited-for submission's line: its dispatch and the compute pipeline's hash
named() { grep -qE "hang record, device [0-9]+:   the waited-for submission: [0-9]+ of [0-9]+ .*1 dispatches.*compute 0x[0-9a-f]+ \(cs h-$hash\)" "$work/$1.log"; }

# 1 a semaphore wait the driver blocks for 6 s
start s1
hd s1 256 gate 6000 sem
r=$?
stop
[ $r = 0 ] && [ "$(recs s1)" = 1 ] &&
  grep -qE "hang record, device [0-9]+ \(pid [0-9]+, hangdisp_check\): vkWaitSemaphores waited [56]\.[0-9] s for the GPU and came back VK_SUCCESS" "$work/s1.log" &&
  named s1
step $? "1 a 6 s semaphore wait: one record naming the held dispatch, cs h-$hash ($(tail -1 "$work/s1.out")): $(show s1 1)"

# 2 the Mali driver's -3 imitated: written at 5 s, while the wait goes on
start s2 VKBRIDGE_ERRATA_IMITATE=wait_retry VKBRIDGE_WAIT_FAKE_ERROR=all:sem
hd s2 256 gate 6000 sem
r=$?
stop
rec_at=$(grep -nE "hang record, device [0-9]+ \(pid" "$work/s2.log" | head -1 | cut -d: -f1)
end_at=$(grep -nE "wait_retry: vkWaitSemaphores: the driver failed the wait \(-3\).*the app gets 0" "$work/s2.log" | head -1 | cut -d: -f1)
[ $r = 0 ] && [ "$(recs s2)" = 1 ] && [ -n "$rec_at" ] && [ -n "$end_at" ] && [ "$rec_at" -lt "$end_at" ] &&
  grep -qE "hang record, device [0-9]+ \(pid [0-9]+, hangdisp_check\): vkWaitSemaphores has waited 5\.[0-9] s for the GPU and still waits \(the driver failed it with -3, retried\)" "$work/s2.log" &&
  named s2
step $? "2 the driver failing the wait (-3, imitated): the record at 5 s, before the wait's end (lines $rec_at < $end_at): $(show s2 1)"

# 3 a fence wait
start s3
hd s3 256 gate 6000 fence
r=$?
stop
[ $r = 0 ] && [ "$(recs s3)" = 1 ] &&
  grep -qE "hang record, device [0-9]+ \(pid [0-9]+, hangdisp_check\): vkWaitForFences waited [56]\.[0-9] s for the GPU and came back VK_SUCCESS" "$work/s3.log" &&
  grep -qE "hang record, device [0-9]+:   the waited-for submission: [0-9]+ of [0-9]+ \(by its fence 0x[0-9a-f]+\)" "$work/s3.log" && named s3
step $? "3 a 6 s fence wait: the record names its fence's submission: $(show s3 1)"

# 4 two held jobs, one episode
start s4
hd s4 256 gate 6000 sem 2
r=$?
stop
[ $r = 0 ] && [ "$(recs s4)" = 1 ] && [ "$(grep -c 'waited [56]\.[0-9] s for the GPU' "$work/s4.log")" = 1 ]
step $? "4 two 6 s jobs in one launch: $(recs s4) record(s) (one episode)"

# 5 the session report lists it
rep=$work/r-s1/malibridge-report.md
grep -qE "hang record, device [0-9]+:   the waited-for submission: .*cs h-$hash" "$rep" 2>/dev/null
step $? "5 malibridge-report.md lists the summary line with cs h-$hash"

# 6 no hang: a normal run writes nothing
start s6
hd s6 256
r1=$?
timeout 60 "$out/wait_check" ok >"$work/s6w.out" 2>&1
r2=$?
stop
[ $r1 = 0 ] && [ $r2 = 0 ] && [ "$(grep -c 'hang record' "$work/s6.log")" = 0 ]
step $? "6 a normal run (hangdisp_check 256, wait_check ok: rc $r1 $r2): $(grep -c 'hang record' "$work/s6.log") hang record line(s)"

# 7 the off switch
start s7 VKBRIDGE_LOST_REPORT=0
hd s7 256 gate 6000 sem
r=$?
stop
[ $r = 0 ] && [ "$(grep -c 'hang record' "$work/s7.log")" = 0 ]
step $? "7 VKBRIDGE_LOST_REPORT=0: no record"

# 9 the record of 2 names what the held submission waits for: the gate, not reached, nothing submitted to signal it
grep -qE "hang record, device [0-9]+:     its wait 1 of 1: semaphore 0x[0-9a-f]+ to 1: a timeline now at 0 \(NOT reached\); NOTHING submitted signals it: the queue waits for a host signal .*none of the last [0-9]+ submission\(s\) signals it" "$work/s2.log"
step $? "9 the held submission's wait named (the gate at 0, nothing submitted signals it): $(grep -E 'its wait 1 of' "$work/s2.log" | head -1 | sed 's/^[0-9:.]* vkbridge-server [A-Z]* //' | cut -c1-300)"

# 10 a binary semaphore signalled first, the timeline second
start s10 VKBRIDGE_ERRATA_IMITATE=wait_retry VKBRIDGE_WAIT_FAKE_ERROR=all:sem
hd s10 256 gate 6000 sem 1 sig2
r=$?
stop
[ $r = 0 ] && [ "$(recs s10)" = 1 ] && named s10 &&
  grep -qE "hang record, device [0-9]+:   the waited-for submission: [0-9]+ of [0-9]+ \(by semaphore 0x[0-9a-f]+ to 1\).*; 1 wait\(s\); it signals 0x[0-9a-f]+, 0x[0-9a-f]+ to 1" "$work/s10.log"
step $? "10 the timeline signalled second (sig2): the waited-for submission found ($(tail -1 "$work/s10.out")): $(grep -E 'the waited-for' "$work/s10.log" | head -1 | sed 's/^[0-9:.]* vkbridge-server [A-Z]* //' | cut -c1-200)"

# privacy: the record's lines carry no paths
[ "$(cat "$work"/s[1-4].log "$work"/s10.log | grep 'hang record' | grep -c '/')" = 0 ]
step $? "8 no path in any record line"

if [ $fails != 0 ]; then
  for n in s1 s2 s3 s10; do echo "  $n hang/wait lines:"; grep -E "hang record|wait_retry" "$work/$n.log" | head -12 | cut -c1-300 | sed 's/^/    /'; done
fi
if [ $fails = 0 ]; then echo "OK: $steps of $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
