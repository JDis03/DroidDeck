#!/bin/bash
# A program's pipeline cache that is full (server_pcache.c, "generations"). A player log (POCO X8 Pro, Mali-G720, Tomb Raider:
# Underworld 8140, 0.5.6): the game's file loaded at 116711 KB beside a 114 MB limit, the run built 2593 pipelines in 183 s at
# ~1 fps ("would be 123294 KB, over the 114 MB limit ... pipelines compiled from now on are not saved"), and the next launch
# did the same: a file full of pipelines the game no longer makes keeps out the ones it does. With a server of its own
# (socket, cache directory), a limit that one set of 40 pipelines fits and two do not (VKBRIDGE_PCACHE_MAX_MB, OVER_X=1):
#   1  run A builds 40 pipelines: saved, and their list is said;
#   2  run B builds 40 others (none of A's): over the limit with A's; they are saved all the same, within the limit
#      (a new generation in place of A's), and that is said with what was found and what was new;
#   3  run C builds B's 40 again: all found in the cache (our count, and on a driver whose cache data grows with its
#      pipelines also the driver's own creation feedback, VKBRIDGE_CACHE_FEEDBACK=1);
#   4  run D builds 50, 40 of them B's: the 10 new fit beside them and are kept with them (no new generation); run E
#      finds all 50;
#   5  two processes on one file (as explorer.exe and tru.exe both were on steam8140.vkpc): one starts a new generation
#      while the other, which loaded the old one, runs on; the other's last save leaves the new generation in place;
#   6  a file with no list of its pipelines (saved by an older build) that goes full (70 more), and a run whose builds are slow
#      (VKBRIDGE_PCACHE_SLOW_MS=0: every build counts as a compile): a new generation starts from what that run builds
#      after it, and the next run finds those;
#   7  VKBRIDGE_PCACHE_GEN=0: as before: the full file keeps run A's pipelines, run B's are not saved (said), C finds none.
#   8  step 2 on a phone under 14 GB of RAM (VKBRIDGE_FAKE_MEMTOTAL_MB=11269), where the file is handed to the driver at its first
# use by default (LAZYLOAD): a run whose 40 pipelines are ALL new (as the first session after vkd3d's
# mb_heap_clamp turns on: every heap-reading shader changes once, RE Village 13,391 new keys on the G720 tablet) still starts a new
#      generation, and the next run finds them;
#   9  the same on a file whose list is PARTIAL (Steam's pre-caching; a player's RE Village file): the build times decide (slow
#      builds), a new generation starts, and the next run finds what was built after it.
# Driver: VKB_HOST_ICD (RADV by default). On a driver whose cache data does not grow with pipelines (lavapipe: the same
# 4130 bytes for 1 or 60), VKBRIDGE_TEST_PCACHE_GROW=1 imitates the growth and step 3's driver count is skipped.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pcgen-$$.sock
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$sock"; if [ -n "$KEEP" ]; then echo "kept $work"; else rm -rf "$work"; fi' EXIT
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
# start <cache dir> <log> <env...>: a server of its own; stop: it ends
start() {
  local c=$1 l=$2; shift 2
  env "$@" MESA_SHADER_CACHE_DISABLE=true VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$l" --cache-dir "$c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset SteamAppId SteamGameId VKBRIDGE_PCACHE_KEY
fsize() { local f; for f in "$1"/*-"$2".vkpc; do [ -f "$f" ] && stat -c %s "$f" && return; done; echo 0; }
# run <app id> <args...>: pcache_check as that Steam game (Vulkan 1.3 for the creation feedback); the server has its end
run() { local id=$1; shift; SteamAppId=$id "$out/pcache_check" --api13 "$@" >>$work/runs.log 2>&1; local r=$?; sleep 1; return $r; }
mark() { wc -l <"$1"; }
# a .keys file's flags (pc_keyhdr bytes 12-15); mkpartial sets PARTIAL (flags |= 1) in a new file put in place by a rename
kflags() { [ -f "$1" ] && od -An -tu4 -j12 -N4 "$1" | tr -d ' ' || echo none; }
mkpartial() {
  local k=$1 f
  f=$(kflags "$k"); [ "$f" = none ] && return 1
  { head -c 12 "$k"; printf "$(printf '\\%03o\\%03o\\%03o\\%03o' $(( (f | 1) & 255 )) $(( (f >> 8) & 255 )) $(( (f >> 16) & 255 )) $(( (f >> 24) & 255 )))"; tail -c +17 "$k"; } >"$k.new" &&
    mv "$k.new" "$k"
}
since() { tail -n +$(($2 + 1)) "$1"; }

# Calibration: bytes a pipeline adds to the driver's cache data
start $work/cal $work/cal.log VKBRIDGE_PROBE=0
run 4280 --first 0 --count 1; s1=$(fsize $work/cal steam4280)
run 4281 --first 0 --count 40; s40=$(fsize $work/cal steam4281)
stop
grow=; per=$(( (s40 - s1) / 39 )); cap=$(( s1 + per * 60 ))
# flat: 100 bytes a pipeline imitated over the driver's header (lavapipe's is 32 bytes in memory, yet it fills the save's whole
# buffer: its files are 4130 bytes), and a limit that its file and 40 or 50 pipelines fit and 70 or 80 do not
if [ "$s40" -le "$s1" ]; then grow="VKBRIDGE_TEST_PCACHE_GROW=100"; per=100; cap=6000; fi
sizeok() { [ -n "$grow" ] || [ "$1" -le "$cap" ]; } # a flat driver's file sizes say nothing
mb=$(awk -v b=$cap 'BEGIN { printf "%.6f", b / 1048576 }')
echo "  calibration: $s1 bytes for 1 pipeline, $s40 for 40 (${per} a pipeline${grow:+, imitated: $grow}); limit $cap bytes"
envs="VKBRIDGE_PCACHE_MAX_MB=$mb VKBRIDGE_PCACHE_OVER_X=1 VKBRIDGE_PROBE=0 VKBRIDGE_CACHE_FEEDBACK=1 $grow"
# found <log> <from line> <app id> <found> <new>: the device's end line says so
found() { since "$1" "$2" | grep -q "steam$3.vkpc this session: [0-9]* listed at the start, $4 of them found, $5 new"; }
# driver <log> <from line> <built> <found>: the driver's creation feedback (only where the cache data grows)
driver() { [ -n "$grow" ] && return 0; since "$1" "$2" | grep -q "$3 pipelines built, $4 of them found in the pipeline cache (the driver's creation feedback)"; }

c=$work/c; l=$work/server.log
start $c $l $envs
# 1
run 4282 --first 0 --count 40
a1=$(fsize $c steam4282)
[ "$a1" -gt 0 ] && grep -q "steam4282.vkpc this session: 0 listed at the start, 0 of them found, 40 new" $l
step $? "run A: 40 pipelines saved ($a1 bytes) and counted"
# 2
m=$(mark $l); run 4282 --first 1000 --count 40 --hold 12
b1=$(fsize $c steam4282)
since $l $m | grep -q "steam4282.vkpc.*a new generation" && found $l $m 4282 0 40 && sizeok "$b1"
step $? "run B: 40 other pipelines over the limit with A's: a new generation in their place ($b1 bytes, limit $cap)$(since $l $m | grep -o 'would be [0-9]* KB, over the [0-9]* KB limit[^:]*: the file keeps what it has' | head -1 | sed 's/^/; said: /')"
# 3
m=$(mark $l); run 4282 --first 1000 --count 40
found $l $m 4282 40 0 && driver $l $m 40 40
step $? "run C: B's 40 found ($(since $l $m | grep -o 'this session: [^;]*' | head -1); driver: $([ -n "$grow" ] && echo 'not counted (imitated growth)' || since $l $m | grep -o '[0-9]* pipelines built, [0-9]* of them found' | head -1))"
# 4
m=$(mark $l); run 4282 --first 990 --count 50
since $l $m | grep -q "steam4282.vkpc.*a new generation"; gen4=$?
found $l $m 4282 40 10 && [ $gen4 != 0 ]; r4a=$?
m=$(mark $l); run 4282 --first 990 --count 50
found $l $m 4282 50 0 && driver $l $m 50 50 && [ $r4a = 0 ]
step $? "run D: 10 new beside B's 40 kept with them (no new generation), run E finds all 50"
# 5
m=$(mark $l); run 4283 --first 0 --count 40
SteamAppId=4283 "$out/pcache_check" --api13 --first 0 --count 5 --hold 22 >>$work/runs.log 2>&1 &
old=$!
sleep 3
run 4283 --first 1000 --count 40 --hold 12
wait $old; sleep 1
m=$(mark $l); run 4283 --first 1000 --count 40
found $l $m 4283 40 0 && driver $l $m 40 40
step $? "two processes on one file: the new generation stays after the other's last save ($(since $l $m | grep -o 'this session: [^;]*' | head -1))"
stop
# 6
c6=$work/c6; l6=$work/server6.log
start $c6 $l6 $envs
run 4284 --first 0 --count 40
stop
mv $c6/*-steam4284.keys $work/ 2>/dev/null # as an older build left it: no list
start $c6 $l6 $envs VKBRIDGE_PCACHE_SLOW_MS=0
m=$(mark $l6); run 4284 --first 1000 --count 70 --hold 12
since $l6 $m | grep -q "steam4284.vkpc.*no complete list" && since $l6 $m | grep -q "steam4284.vkpc.*a new generation"; r6a=$?
run 4284 --first 1100 --count 40 --hold 12
m=$(mark $l6); run 4284 --first 1100 --count 40
found $l6 $m 4284 40 0 && [ $r6a = 0 ]
step $? "a full file with no list and slow builds: a new generation; the next run finds what was built after it"
stop
# 7
c7=$work/c7; l7=$work/server7.log
start $c7 $l7 $envs VKBRIDGE_PCACHE_GEN=0
run 4285 --first 0 --count 40
a7=$(fsize $c7 steam4285)
m=$(mark $l7); run 4285 --first 1000 --count 40 --hold 12
b7=$(fsize $c7 steam4285)
since $l7 $m | grep -q "steam4285.vkpc would be .*the file keeps what it has" && ! since $l7 $m | grep -q "a new generation"; r7a=$?
m=$(mark $l7); run 4285 --first 1000 --count 40
grep -q "VKBRIDGE_PCACHE_GEN=0" $l7 && [ "$b7" = "$a7" ] && [ $r7a = 0 ] && driver $l7 $m 40 0
step $? "VKBRIDGE_PCACHE_GEN=0: the full file keeps A's ($b7 bytes), B's not saved, C: $([ -n "$grow" ] && echo 'driver not counted' || since $l7 $m | grep -o '[0-9]* pipelines built, [0-9]* of them found' | head -1)"
stop
# 8 (LAZYLOAD default on a phone under 14 GB: the file is parked at the start and handed at the first pipeline)
lz="VKBRIDGE_FAKE_MEMTOTAL_MB=11269 VKBRIDGE_PCACHE_PARK_MIN_KB=0 VKBRIDGE_PCACHE_MMAP=all"
lazydef() { since "$1" "$2" | grep -q "not handed to the driver at the start.*by default on a device under 14 GB of RAM"; }
c8=$work/c8; l8=$work/server8.log
start $c8 $l8 $envs $lz
run 4286 --first 0 --count 40
m=$(mark $l8); run 4286 --first 1000 --count 40 --hold 12
b8=$(fsize $c8 steam4286)
lazydef $l8 $m && since $l8 $m | grep -q "steam4286.vkpc.*a new generation" && found $l8 $m 4286 0 40 && sizeok "$b8"; r8a=$?
m=$(mark $l8); run 4286 --first 1000 --count 40
lazydef $l8 $m && found $l8 $m 4286 40 0 && [ $r8a = 0 ]
step $? "under 14 GB (parked at the start by default): a run of 40 all-new pipelines on a listed full file starts a new generation ($b8 bytes), the next run finds all 40"
stop
# 9 (the same, the file's list PARTIAL)
c9=$work/c9; l9=$work/server9.log
start $c9 $l9 $envs $lz
run 4287 --first 0 --count 40
stop
k9=$(ls $c9/*-steam4287.keys 2>/dev/null | head -1)
mkpartial "$k9"; f9=$(kflags "$k9")
start $c9 $l9 $envs $lz VKBRIDGE_PCACHE_SLOW_MS=0
m=$(mark $l9); run 4287 --first 1000 --count 70 --hold 12
lazydef $l9 $m && since $l9 $m | grep -q "steam4287.vkpc.*its list is partial" && since $l9 $m | grep -q "steam4287.vkpc.*a new generation"; r9a=$?
run 4287 --first 1100 --count 40 --hold 12
m=$(mark $l9); run 4287 --first 1100 --count 40
found $l9 $m 4287 40 0 && [ $r9a = 0 ] && [ $((f9 & 1)) = 1 ]
step $? "under 14 GB, a PARTIAL list (flags $f9) and slow builds: a new generation; the next run finds what was built after it"
stop
cp $l $out/t-pcachegen-server.log 2>/dev/null
if [ $fails = 0 ]; then echo "OK: full pipeline caches start a new generation${grow:+ (growth imitated)}"; else echo "FAILED: $fails step(s) (server log in $out/t-pcachegen-server.log)"; exit 1; fi
