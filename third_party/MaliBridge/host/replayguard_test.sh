#!/bin/bash
# One runaway compile from Steam's shader pre-caching must not end the server (a player log: Mali-G925 r49p1):
# fossilize_replay's vkCreateComputePipelines grew the server +708 MB then +1986 MB in two seconds, Scudo aborted ("internal map
# failure (error desc=Out of memory)", SIGABRT on the vkb-compile runner), status 134 took every client down, and nothing was
# written to stuck-pipelines, so every next start died the same way. Imitated on lavapipe with the server's test hook
# VKBRIDGE_TEST_CRASH_PIPELINE=grow (a marked pipeline's compile allocates VKBRIDGE_TEST_GROW_MB every
# VKBRIDGE_TEST_GROW_EVERY_MS, VKBRIDGE_TEST_GROW_ABORT_MB: then abort) / =abort (aborts at once). The replay client is
# pcache_check named fossilize_replay (comm 'fossilize_repla', a steam4300.dl key), 60 compute pipelines, the 31st marked.
#   1  FINGERPRINT: replay grows 100 MB / 50 ms, abort at 2500 MB, a game client compiling beside it: the compile is cut
#      ('compile cut' at 768..1400 MB), the server lives, the marked pipeline fails and the other 59 build, the game client
#      finishes, stuck-pipelines gets one x=1 line, the server's peak resident memory under 1.6 GB;
#   2  RESTART on the same cache dir: the marked pipeline fails at once (< 50 ms, its compile never starts), one pipeline
#      'get(s) their fallback at once';
#   3  ABORT-ONLY (the cut off: VKBRIDGE_COMPILE_GROW_CUT_MB=0; =abort): the server still dies (134) but writes the x=1 line,
#      and the next start gives the pipeline its fallback at once (server alive);
#   4  NO CHANGE: a GAME client's compile growing to 1200 MB is not cut and builds; a replay compile growing slowly to 700 MB
#      (40 MB / 250 ms) is not cut and builds;
#   5  PARK IN MALLOC: a replay compile growing in 4 KB blocks (a malloc storm): cut, its runner stopped ('park deferred N
#      time(s)' line), and a game client then builds 200 pipelines (no allocator deadlock);
#   6  NO FALSE SUSPECT: an abort in a plain request (vkBindImageMemory) while a replay compile is in flight: no x=1 line.
# lavapipe only (deliberate aborts). Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
LVP=/usr/share/vulkan/icd.d/lvp_icd.json
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$work"/*.sock; if [ -n "$KEEP" ]; then echo "kept $work"; else rm -rf "$work"; fi' EXIT
unset SteamAppId SteamGameId VKBRIDGE_PCACHE_KEY WAYLAND_DISPLAY DISPLAY
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
mkdir -p "$work/fz"
ln -sf "$out/pcache_check" "$work/fossilize_replay"
FZ=$work/steamapps/shadercache/4300/fozpipelinesv6/steam_pipeline_cache.foz

# start <tag> <cache tag> [ENV=V ...]: a server of its own (socket, log) on the cache dir <cache tag>
start() {
  local tag=$1 ct=$2; shift 2
  sock=$work/$tag.sock; cache=$work/c-$ct; log=$work/$tag.log
  env VKBRIDGE_PROBE=0 VK_DRIVER_FILES=$LVP VK_ICD_FILENAMES=$LVP "$@" \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >$work/$tag.out 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.1; done
}
# stop: the server's exit status (143 = it was alive and stopped here)
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; st=$?; srv=; }
ended() { wait $srv 2>/dev/null; st=$?; srv=; } # it died on its own
alive() { kill -0 $srv 2>/dev/null; }
cl() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$@"; }
replay() { cl "$work/fossilize_replay" "$FZ" --first 0 --count 60 --mark-one 30 --drop "$@"; }
x1() { cat "$work/c-$1/stuck-pipelines.2" 2>/dev/null | awk '/ x=1( |$)/ {n++} END {print n+0}'; }
hwm() { awk '/^VmHWM:/ {print int($2/1024)}' /proc/$srv/status 2>/dev/null; }
mres() { grep -o 'marked pipeline 30: result [-0-9]* in [0-9.]* ms' "$1"; }
mres_r() { mres "$1" | awk '{print $5}'; }
mres_ms() { mres "$1" | awk '{print $7}'; }

# 1 FINGERPRINT
G="VKBRIDGE_TEST_CRASH_PIPELINE=grow VKBRIDGE_TEST_GROW_MB=100 VKBRIDGE_TEST_GROW_EVERY_MS=50 VKBRIDGE_TEST_GROW_MAX_MB=3000 VKBRIDGE_TEST_GROW_ABORT_MB=2500 VKBRIDGE_TEST_GROW_BLOCK_KB=256"
start s1 r1 $G
cl env SteamAppId=4303 "$out/pcache_check" --first 500000 --count 200 --rate 25 --drop >$work/s1-game.out 2>&1 &
game=$!
sleep 0.5
replay >$work/s1-replay.out 2>&1
wait $game; gst=$?
sleep 0.5
peak=$(hwm)
if alive; then stop; up=1; else ended; up=0; fi
cutl=$(grep -m1 'compile cut:' $work/s1.log | sed 's/.*compile cut: //')
cutmb=$(grep -m1 -o 'compile cut: .* grew +[0-9]* MB' $work/s1.log | grep -o '+[0-9]* MB' | grep -o '[0-9]*')
echo "  [1] server $( [ $up = 1 ] && echo alive || echo "died, status $st" ); crash line: $(grep -m1 -o 'crashed with signal [0-9]* .* in [A-Za-z]*' $work/s1.log | head -c 90)"
echo "  [1] cut: ${cutl:-none}"
echo "  [1] replay: $(mres $work/s1-replay.out); $(grep -m1 '^made' $work/s1-replay.out); game client rc $gst: $(tail -1 $work/s1-game.out | head -c 60); x=1 lines $(x1 r1); peak resident ${peak:-?} MB"
[ $up = 1 ] && [ -n "$cutmb" ] && [ "$cutmb" -ge 768 ] && [ "$cutmb" -le 1400 ] && [ "$(mres_r $work/s1-replay.out)" = -3 ] &&
  grep -q '^made 59, marked failed 1' $work/s1-replay.out && [ $gst = 0 ] && [ "$(x1 r1)" = 1 ] && [ -n "$peak" ] && [ "$peak" -lt 1600 ]
step $? "1 a runaway replay compile is cut (+${cutmb:-?} MB), the server lives (status ${st:-?}), 59 + game build, x=1 lines $(x1 r1), peak ${peak:-?} MB"

# 2 RESTART on the same cache dir
start s2 r1 $G
replay >$work/s2-replay.out 2>&1
if alive; then stop; up=1; else ended; up=0; fi
ms=$(mres_ms $work/s2-replay.out); grows=$(grep -c 'test: growing on purpose' $work/s2.log)
atonce=$(grep -c '1 pipeline(s) the driver never finished compiling get their fallback at once' $work/s2.log)
echo "  [2] replay: $(mres $work/s2-replay.out); $(grep -m1 '^made' $work/s2-replay.out); grow hooks run $grows; 'fallback at once' lines $atonce"
[ $up = 1 ] && [ "$(mres_r $work/s2-replay.out)" = -3 ] && [ -n "$ms" ] && awk -v m="$ms" 'BEGIN {exit !(m < 50)}' && [ "$grows" = 0 ] && [ "$atonce" = 1 ]
step $? "2 the next start: the pipeline fails at once (${ms:-?} ms, compile not started: $grows), $atonce 'fallback at once' line"

# 3 ABORT-ONLY: the crash record alone
start s3 r3 VKBRIDGE_TEST_CRASH_PIPELINE=abort VKBRIDGE_COMPILE_GROW_CUT_MB=0
replay >$work/s3-replay.out 2>&1
sleep 0.5
if alive; then stop; up=1; else ended; up=0; fi
st3=$st; x3=$(x1 r3)
start s3b r3 VKBRIDGE_TEST_CRASH_PIPELINE=abort VKBRIDGE_COMPILE_GROW_CUT_MB=0
replay >$work/s3b-replay.out 2>&1
if alive; then stop; up2=1; else ended; up2=0; fi
echo "  [3] first server $( [ $up = 1 ] && echo alive || echo "died, status $st3" ); x=1 lines $x3; restart: $(mres $work/s3b-replay.out), server $( [ $up2 = 1 ] && echo alive || echo died)"
[ $up = 0 ] && [ "$st3" = 134 ] && [ "$x3" = 1 ] && [ $up2 = 1 ] && [ "$(mres_r $work/s3b-replay.out)" = -3 ] && [ "$(grep -c 'aborting on purpose' $work/s3b.log)" = 0 ]
step $? "3 an abort inside a compile writes its x=1 line ($x3; status $st3); the next start gives the fallback at once"

# 4 NO CHANGE: a game's big compile; a slow replay compile
start s4 r4 VKBRIDGE_TEST_CRASH_PIPELINE=grow VKBRIDGE_TEST_GROW_MB=100 VKBRIDGE_TEST_GROW_EVERY_MS=50 VKBRIDGE_TEST_GROW_MAX_MB=1200
cl env SteamAppId=4303 "$out/pcache_check" --first 0 --count 60 --mark-one 30 --drop >$work/s4-game.out 2>&1
if alive; then stop; up=1; else ended; up=0; fi
cuts=$(grep -c 'compile cut:' $work/s4.log)
start s4b r4b VKBRIDGE_TEST_CRASH_PIPELINE=grow VKBRIDGE_TEST_GROW_MB=40 VKBRIDGE_TEST_GROW_EVERY_MS=250 VKBRIDGE_TEST_GROW_MAX_MB=700
replay >$work/s4b-replay.out 2>&1
if alive; then stop; up2=1; else ended; up2=0; fi
cuts2=$(grep -c 'compile cut:' $work/s4b.log)
echo "  [4] game 1200 MB: $(mres $work/s4-game.out), cuts $cuts; replay 40 MB/250 ms to 700 MB: $(mres $work/s4b-replay.out), cuts $cuts2"
[ $up = 1 ] && [ $up2 = 1 ] && [ "$(mres_r $work/s4-game.out)" = 0 ] && [ "$(mres_r $work/s4b-replay.out)" = 0 ] && [ "$cuts" = 0 ] && [ "$cuts2" = 0 ]
step $? "4 a game's 1200 MB compile and a slow 700 MB replay compile build as before (cuts $cuts / $cuts2)"

# 5 PARK IN MALLOC: 4 KB blocks
start s5 r5 VKBRIDGE_TEST_CRASH_PIPELINE=grow VKBRIDGE_TEST_GROW_MB=100 VKBRIDGE_TEST_GROW_EVERY_MS=50 VKBRIDGE_TEST_GROW_MAX_MB=2500 VKBRIDGE_TEST_GROW_BLOCK_KB=4
replay >$work/s5-replay.out 2>&1
sleep 1.5
t0=$(date +%s.%N)
cl env SteamAppId=4304 timeout 20 "$out/pcache_check" --first 700000 --count 200 --drop >$work/s5-game.out 2>&1; g5=$?
t5=$(awk -v a="$t0" -v b="$(date +%s.%N)" 'BEGIN {printf "%.1f", b - a}')
if alive; then stop; up=1; else ended; up=0; fi
dl=$(grep -m1 -o 'park deferred [0-9]* time(s)[^;]*' $work/s5.log)
echo "  [5] cut: $(grep -m1 -o 'compile cut: .* grew +[0-9]* MB' $work/s5.log | grep -o '+[0-9]* MB'); ${dl:-no park line}; then 200 pipelines: rc $g5 in $t5 s ($(tail -1 $work/s5-game.out | head -c 50))"
[ $up = 1 ] && [ -n "$dl" ] && [ $g5 = 0 ] && [ "$(mres_r $work/s5-replay.out)" = -3 ]
step $? "5 a cut compile inside a malloc storm is stopped (${dl:-none}) and 200 more pipelines build in $t5 s"

# 6 NO FALSE SUSPECT: an abort outside any compile
start s6 r6 VKBRIDGE_TEST_CRASH_PIPELINE=grow VKBRIDGE_TEST_GROW_MB=40 VKBRIDGE_TEST_GROW_EVERY_MS=250 VKBRIDGE_TEST_GROW_MAX_MB=700 \
  VKBRIDGE_TEST_CRASH_CMD=vkBindImageMemory VKBRIDGE_TEST_CRASH_ABORT=-
replay >$work/s6-replay.out 2>&1 &
rp=$!
sleep 1.5
cl "$out/vkbridge-smoke" >$work/s6-smoke.out 2>&1
wait $rp
sleep 0.5
if alive; then stop; up=1; else ended; up=0; fi
inflight=$(grep -c 'test: growing on purpose' $work/s6.log)
echo "  [6] server $( [ $up = 1 ] && echo alive || echo "died, status $st" ) ($(grep -m1 -o 'crashed with signal [0-9]* .* in [A-Za-z]*' $work/s6.log | head -c 70)); replay compile begun $inflight; x=1 lines $(x1 r6)"
[ $up = 0 ] && [ "$st" = 134 ] && [ "$inflight" = 1 ] && [ "$(x1 r6)" = 0 ]
step $? "6 an abort in a plain request while a replay compile runs writes no suspect ($(x1 r6) x=1 lines)"

[ $fails = 0 ] && echo "OK: replayguard_test $steps steps" || echo "FAILED: replayguard_test $fails of $steps"
[ $fails = 0 ]
