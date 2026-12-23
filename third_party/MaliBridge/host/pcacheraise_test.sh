#!/bin/bash
# A program's pipeline cache that grows past its plain limit DURING a session while memory is plentiful (RE Village on the
# S10+, test77pp A1: 15922 listed, 8752 found, 8640 new; 'would be 193274 KB, over the 180 MB limit ... pipelines compiled
# from now on are not saved' with 965 MB free, so the castle's ~1.7k new pipelines are compiled again at every launch). The
# limit may already reach PC_OVER_X times itself when memory is plentiful (free > PC_OVER_FREE_X times the limit), but only
# a file that is over it at the device's START got that. A server of its own (lavapipe, growth imitated at 20 KB a
# pipeline), limit 1 MB (40 pipelines fit, 70 do not), OVER_X 2:
#   1  run A builds 0..39: saved;
#   2  run B builds 0..69 (40 found, 30 new: no new generation, found > new): with memory plentiful the limit is raised
#      ('raised' line) and the 70 are saved, not 'full';
#   3  run C builds 0..69: all 70 found, 0 new;
#   4  the same with memory short (VKBRIDGE_FAKE_MEMAVAIL_MB=2, under 4 x the limit): no raise, full as before;
#   5  free far above 4 x the limit but memory LOW (500 of 8000 MB: under RAM/8 at the device's start and at the save):
# no raise (guard: 12 GB phones sit at 0.5-1.3 GB free in RE Village).
#   6  a program flagged as having run short of memory here before (<file>.danger, as a session under 512 MB free writes
# it): never raised, whatever the memory now (the phones that get killed see no change);
#   7  unflagged, memory plentiful at the device's START and low at the save (6000 then 600 of 8000 MB: low, not under 512 through
#      VKBRIDGE_FAKE_MEMAVAIL_MB=@<file>): raised, and the line names the start rule (RE Village on the S10+: 4.7-5.3 GB free
#      at the start, 0.9 GB at the castle load where the cache went over);
#   8  a session that drops under 512 MB free writes the flag (<file>.danger appears).
# Memory is imitated in every arm (plenty = 6000 of 8000 MB), so the host's own free memory decides nothing.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pcraise-$$.sock
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$sock"; if [ -n "$KEEP" ]; then echo "kept $work"; else rm -rf "$work"; fi' EXIT
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
start() {
  local c=$1 l=$2; shift 2
  env -u VKBRIDGE_FAKE_MEMAVAIL_MB "$@" VKBRIDGE_PROBE=0 VKBRIDGE_TEST_PCACHE_GROW=20000 VKBRIDGE_PCACHE_MAX_MB=1 VKBRIDGE_PCACHE_OVER_X=2 \
      VKBRIDGE_PCACHE_PARK_S=0 MESA_SHADER_CACHE_DISABLE=true VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$l" --cache-dir "$c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset SteamAppId SteamGameId VKBRIDGE_PCACHE_KEY
run() { local id=$1; shift; SteamAppId=$id "$out/pcache_check" --api13 "$@" >>$work/runs.log 2>&1; local r=$?; sleep 1; return $r; }
# plenty of memory
start $work/c $work/a.log VKBRIDGE_FAKE_MEMAVAIL_MB=6000 VKBRIDGE_FAKE_MEMTOTAL_MB=8000
run 4300 --first 0 --count 40
grep -q "steam4300.vkpc this session: 0 listed at the start, 0 of them found, 40 new" $work/a.log
step $? "1 run A: 40 built and saved"
m=$(wc -l < $work/a.log); run 4300 --first 0 --count 70
tail -n +$((m + 1)) $work/a.log > $work/b.log
grep -q "steam4300.vkpc.*limit.*raised" $work/b.log && ! grep -q "steam4300.vkpc.*not saved\|steam4300.vkpc full" $work/b.log
step $? "2 run B (40 found, 30 new) with memory plentiful: the limit raised, not full ($(grep -o 'limit[^;]*raised[^;]*' $work/b.log | head -1)$(grep -o 'steam4300.vkpc full' $work/b.log | head -1))"
m=$(wc -l < $work/a.log); run 4300 --first 0 --count 70
tail -n +$((m + 1)) $work/a.log | grep -q "steam4300.vkpc this session: 70 listed at the start, 70 of them found, 0 new"
step $? "3 run C finds all 70 ($(tail -n +$((m + 1)) $work/a.log | grep -o 'steam4300.vkpc this session: [^;]*' | head -1))"
stop
# memory short: no raise
start $work/d $work/d.log VKBRIDGE_FAKE_MEMAVAIL_MB=2 VKBRIDGE_FAKE_MEMTOTAL_MB=8000
run 4301 --first 0 --count 40
m=$(wc -l < $work/d.log); run 4301 --first 0 --count 70
tail -n +$((m + 1)) $work/d.log > $work/e.log
! grep -q "steam4301.vkpc.*limit.*raised" $work/e.log && grep -q "steam4301.vkpc" $work/e.log && grep -q "over the .* limit" $work/e.log
step $? "4 memory short (2 MB free): no raise, full as before"
stop
# free above 4x the limit, but memory low
start $work/f $work/f.log VKBRIDGE_FAKE_MEMAVAIL_MB=500 VKBRIDGE_FAKE_MEMTOTAL_MB=8000
run 4302 --first 0 --count 40
m=$(wc -l < $work/f.log); run 4302 --first 0 --count 70
tail -n +$((m + 1)) $work/f.log > $work/g.log
! grep -q "steam4302.vkpc.*limit.*raised" $work/g.log && grep -q "over the .* limit" $work/g.log
step $? "5 memory low (500 of 8000 MB, free > 4 x limit): no raise ($(grep -o 'limit raised[^(]*' $work/g.log | head -1))"
stop
# flagged before: no raise even with plenty
start $work/h $work/h.log VKBRIDGE_FAKE_MEMAVAIL_MB=6000 VKBRIDGE_FAKE_MEMTOTAL_MB=8000
run 4303 --first 0 --count 40
for f in $work/h/*-steam4303.vkpc; do echo "11-19 test" > "$f.danger"; done
m=$(wc -l < $work/h.log); run 4303 --first 0 --count 70
tail -n +$((m + 1)) $work/h.log > $work/i.log
! grep -q "steam4303.vkpc.*limit.*raised" $work/i.log && grep -q "over the .* limit" $work/i.log
step $? "6 flagged (ran short here before): no raise with memory plentiful"
stop
# plentiful at the device's start, low at the save
echo 6000 > $work/mem.txt
start $work/j $work/j.log VKBRIDGE_FAKE_MEMAVAIL_MB=@$work/mem.txt VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_PCACHE_SAVE_S=60
run 4304 --first 0 --count 40
m=$(wc -l < $work/j.log)
( SteamAppId=4304 "$out/pcache_check" --api13 --first 0 --count 40 --hold 6 --then 30 >>$work/runs.log 2>&1 ) &
cp=$!; sleep 3; echo 600 > $work/mem.txt; wait $cp; sleep 1
tail -n +$((m + 1)) $work/j.log > $work/k.log
grep -q "steam4304.vkpc.*limit raised.*start" $work/k.log && ! grep -q "steam4304.vkpc full" $work/k.log
step $? "7 plentiful at the start, low at the save: raised by the start rule ($(grep -o 'limit raised[^)]*' $work/k.log | head -1))"
stop
# a session under 512 MB writes the flag
start $work/l $work/l.log VKBRIDGE_FAKE_MEMAVAIL_MB=300 VKBRIDGE_FAKE_MEMTOTAL_MB=8000 VKBRIDGE_PCACHE_SAVE_S=2
run 4305 --first 0 --count 10 --hold 5
ls $work/l/*-steam4305.vkpc.danger >/dev/null 2>&1
step $? "8 a session under 512 MB free writes the flag ($(ls $work/l/ | grep -c danger) flag file)"
stop
[ $fails = 0 ] && echo "OK: 8 steps" || { echo "FAILED: $fails of 8 steps"; exit 1; }
