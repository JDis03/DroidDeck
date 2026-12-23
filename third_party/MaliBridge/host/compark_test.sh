#!/bin/bash
# A crash on the driver's OWN compiler thread ends the whole session (a player log, Forza Horizon 4 on a Mali-G925 r49p1,
# two uploads of one evening: 'crashed with signal 11 (code 1, address 0x40) in (no Vulkan call), pc ... (libGLES_mali.so+0x1f16048)'
# on thread "mali-compiler", the same pc two CONTAINED compile faults on the server's own compile runners had 55 s before; the
# run after it died the same way 111 s in, with the same fragment shader in flight in another pipeline). The guard's arm is per
# thread, so a fault on the driver's thread was never contained: suspects were written and the process died.
# Now the faulting compiler thread is stopped where it is (no jump: it has no arm) and the server goes on; the compiles in flight
# at the fault get their fallback at once. If the driver needs that thread after all (a compile that began after the stop stays
# in the driver VKBRIDGE_COMPILER_PARK_STALL_S), the thread is let go and dies of its fault exactly as before.
# Imitations (server_guard.c test_fault): =worker: a marked pipeline's compile has a thread named "mali-compiler" fault inside
# libc while the call waits for it; =workerq: one such thread serves EVERY compile (a driver that needs it for every later one).
# Each boot is a server of its own on one cache directory, with crash_contain_check --standin (the pipeline whose fragment stage
# is marked, asked for twice: real / standin / failed).
#   1 the fault on the driver's compiler thread: the server lives, both asks draw the stand-in, a second program after it too;
#   2 the next start: no crash either (the stand-in at once or one more stopped thread), and the run after that none at all;
#   3 a driver that needs its compiler thread for every compile: the thread is let go as soon as a compile begun after the
#     stop sleeps in the driver (VKBRIDGE_COMPILER_PARK_IDLE_S, 2 s, not the 15 s backstop) and the server dies of the fault
#     as before, the suspects written (the worst case is the old outcome, about 3 s later);
#   4 VKBRIDGE_COMPILER_PARK=0: the fault kills the server as before;
#   5 no fault: the compiles are the driver's as before (real real), no stop line.
# The fragment shader a crash was in (bad-stages, server_guard.c bst_*; the same player's second upload died with the
# fragment shader of the first one's contained crash in flight, paired with another vertex shader). crash_contain_check --pair:
# 0 marked fragment stage, 1 its fragment shader with another vertex shader, 2 the stages of 0 unmarked:
#   6 a contained crash (=1): the new pairing gets the stand-in at once, in that run and the next, one line naming the shader;
#     the pipeline with the crashed one's own stages is the driver's (real);
#   7 VKBRIDGE_BAD_STAGES=0: the new pairing is the driver's;
#   8 a suspect at ONE compiler-thread fault (=worker, blind: two were in flight in the player log) does not condemn the shader;
#     at a second fault (another run) it does.
# Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
fails=0
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-compark-$$.sock
work=$(mktemp -d)
trap 'rm -rf "$work"; rm -f "$sock"' EXIT
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}
# start VAR=value...: a server of its own on $work/c (pid in $srv)
start() {
  rm -f "$sock"
  : > "$work/server.log"
  env VKBRIDGE_COMPILE_TIMEOUT_S=2 "$@" VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
client() { # client <log>: crash_contain_check --standin against the running server; RESULT words in $res
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/crash_contain_check" --standin >"$1" 2>&1
  res=$(grep -o '^RESULT [0-9]* [a-z]*' "$1" | awk '{print $3}' | tr '\n' ' ')
}
# boot VAR=value...: start, one client, then (alive=1 if the server still ran) the server gone
boot() {
  start "$@"
  client "$work/t.log"
  sleep 0.5
  alive=0; kill -0 $srv 2>/dev/null && alive=1
  kill $srv 2>/dev/null; wait $srv 2>/dev/null
  crashed=$(grep -c 'crashed with signal' "$work/server.log")
  parked=$(grep -c 'compiler thread .* faulted .* stopped where it is' "$work/server.log")
  cp "$work/server.log" "$work/boot-$((++nboot)).log"
}
nboot=0
list() { sed 's/ #.*//; s/.* m=/m=/' "$work/c/stuck-pipelines.2" 2>/dev/null | tr '\n' ' '; }
step() { # step <0|1> <text>
  if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi
}
said() { grep -m3 -E 'compiler thread|COMPILER_PARK|crashed with signal|marked as suspects|TIMED OUT|stand-in at once|for good' "$work/server.log" | cut -c1-260 | sed 's/^/      /'; }

# 1 the fault on the driver's compiler thread: the server lives
rm -rf "$work/c"; bad=
start VKBRIDGE_TEST_CRASH_PIPELINE=worker
client "$work/t.log"; res1=$res
client "$work/t2.log"; res2=$res
sleep 0.5
alive=0; kill -0 $srv 2>/dev/null && alive=1
kill $srv 2>/dev/null; wait $srv 2>/dev/null
crashed=$(grep -c 'crashed with signal' "$work/server.log")
parked=$(grep -c 'compiler thread .* faulted .* stopped where it is' "$work/server.log")
cp "$work/server.log" "$work/step1.log"
echo "  step 1: first program '$res1' second '$res2' crashed=$crashed parked=$parked alive=$alive list: $(list)"; said
[ "$crashed" = 0 ] || bad="$bad crashed"
[ "$alive" = 1 ] || bad="$bad server-gone"
[ "$parked" = 1 ] || bad="$bad no-stop-line"
[ "$res1" = "standin standin " ] || bad="$bad first-program"
[ "$res2" = "standin standin " ] || bad="$bad second-program"
grep -q "marked as suspects" "$work/server.log" || bad="$bad no-suspects"
step $([ -z "$bad" ] && echo 0 || echo 1) "a fault on the driver's compiler thread: the server lives, the stand-in draws$bad"

# 2 the next starts on that cache: no crash
bad=
boot VKBRIDGE_TEST_CRASH_PIPELINE=worker
echo "  step 2 boot 2: '$res' crashed=$crashed parked=$parked alive=$alive list: $(list)"; said
[ "$crashed" = 0 ] && [ "$alive" = 1 ] && [ "$res" = "standin standin " ] || bad="$bad boot2"
boot VKBRIDGE_TEST_CRASH_PIPELINE=worker
echo "  step 2 boot 3: '$res' crashed=$crashed parked=$parked alive=$alive"
[ "$crashed" = 0 ] && [ "$alive" = 1 ] && [ "$res" = "standin standin " ] || bad="$bad boot3"
boot VKBRIDGE_TEST_CRASH_PIPELINE=worker
echo "  step 2 boot 4: '$res' crashed=$crashed parked=$parked alive=$alive"
[ "$crashed" = 0 ] && [ "$parked" = 0 ] && [ "$res" = "standin standin " ] || bad="$bad boot4"
step $([ -z "$bad" ] && echo 0 || echo 1) "the next starts get past it without a crash, and stop asking the driver$bad"

# 3 the driver needs its one compiler thread for every compile: let go after the stall, dies as before
rm -rf "$work/c"; bad=
t0=$(date +%s)
boot VKBRIDGE_TEST_CRASH_PIPELINE=workerq
el=$(( $(date +%s) - t0 ))
# the stop's own line has no time; the watchdog's line right after it does
ts() { grep -m1 "$1" "$work/server.log" | cut -d' ' -f1 | awk -F: '{print $1*3600+$2*60+$3}'; }
gap=$(awk -v a="$(ts 'driver compiler thread stopped (')" -v b="$(ts 'needs its compiler thread')" 'BEGIN{ if (a=="" || b=="") print 99; else printf "%.1f", b-a }')
echo "  step 3: '$res' crashed=$crashed parked=$parked alive=$alive ${el}s, let go ${gap} s after the stop; list: $(list)"; said
awk -v g="$gap" 'BEGIN{ exit !(g <= 4.0) }' || bad="$bad slow-release"
[ "$crashed" = 1 ] || bad="$bad no-death"
[ "$parked" = 1 ] || bad="$bad no-stop-line"
grep -q "the driver needs its compiler thread" "$work/server.log" || bad="$bad no-release-line"
grep -q "marked as suspects" "$work/server.log" || bad="$bad no-suspects"
[ "$(grep -c 'marked as suspects' "$work/server.log")" -le 1 ] || bad="$bad suspects-twice"
step $([ -z "$bad" ] && echo 0 || echo 1) "a driver that needs its compiler thread: let go after the stall, the server dies as before$bad"

# 4 the switch
rm -rf "$work/c"; bad=
boot VKBRIDGE_TEST_CRASH_PIPELINE=worker VKBRIDGE_COMPILER_PARK=0
echo "  step 4: '$res' crashed=$crashed parked=$parked alive=$alive"
[ "$crashed" = 1 ] && [ "$parked" = 0 ] || bad="$bad switch"
step $([ -z "$bad" ] && echo 0 || echo 1) "VKBRIDGE_COMPILER_PARK=0: the fault kills the server as before$bad"

# 5 no fault: as before
rm -rf "$work/c"; bad=
boot
echo "  step 5: '$res' crashed=$crashed parked=$parked alive=$alive"
[ "$res" = "real real " ] && [ "$crashed" = 0 ] && [ "$parked" = 0 ] && ! grep -q "compiler thread" "$work/server.log" || bad="$bad plain"
step $([ -z "$bad" ] && echo 0 || echo 1) "no fault: the driver's compiles as before$bad"

# 6 a contained crash: the fragment shader in a new pairing
pair() { # pair VAR=value...: a boot with crash_contain_check --pair
  start "$@"
  client_pair "$work/t.log"
  sleep 0.5
  alive=0; kill -0 $srv 2>/dev/null && alive=1
  kill $srv 2>/dev/null; wait $srv 2>/dev/null
  crashed=$(grep -c 'crashed with signal' "$work/server.log")
  hits=$(grep -c 'uses fragment shader h-[0-9a-f]* that crashed the driver' "$work/server.log")
  cp "$work/server.log" "$work/pair-$((++npair)).log"
}
npair=0
client_pair() {
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/crash_contain_check" --pair >"$1" 2>&1
  res=$(grep -o '^RESULT [0-9]* [a-z]*' "$1" | awk '{print $3}' | tr '\n' ' ')
}
rm -rf "$work/c"; bad=
pair VKBRIDGE_TEST_CRASH_PIPELINE=1
echo "  step 6 crash run: '$res' crashed=$crashed hits=$hits alive=$alive"; grep -m3 -E 'CONTAINED|fragment shader h-' "$work/server.log" | cut -c1-260 | sed 's/^/      /'
[ "$res" = "failed standin real " ] && [ "$hits" = 1 ] && [ "$alive" = 1 ] || bad="$bad crash-run"
grep -q 'CONTAINED driver crash' "$work/server.log" || bad="$bad no-contained"
pair
echo "  step 6 next run: '$res' crashed=$crashed hits=$hits"; grep -m2 'fragment shader h-' "$work/server.log" | cut -c1-260 | sed 's/^/      /'
[ "$res" = "real standin real " ] && [ "$hits" = 1 ] || bad="$bad next-run"
# the same pipeline crashing again in a later run (a game's own pipeline the driver always faults: BMI on the G720 since
# test54, 2 CONTAINED a run) keeps ONE line on file, not one more a run
pair VKBRIDGE_TEST_CRASH_PIPELINE=1
bl=$(find "$work/c" -name bad-stages -exec cat {} + 2>/dev/null | grep -c "^h-")
echo "  step 6 crash again: '$res' crashed=$crashed hits=$hits; bad-stages lines $bl"
[ "$bl" = 1 ] && [ "$hits" = 1 ] || bad="$bad dup-line($bl)"
step $([ -z "$bad" ] && echo 0 || echo 1) "a fragment shader that crashed the driver: a new pairing gets the stand-in at once, this run and the next$bad"

# 7 the switch
bad=
pair VKBRIDGE_BAD_STAGES=0
echo "  step 7: '$res' hits=$hits"
[ "$res" = "real real real " ] && [ "$hits" = 0 ] || bad="$bad switch"
step $([ -z "$bad" ] && echo 0 || echo 1) "VKBRIDGE_BAD_STAGES=0: the new pairing is the driver's$bad"

# 8 a suspect of one compiler-thread fault: not condemned; of two: condemned
rm -rf "$work/c"; bad=
pair VKBRIDGE_TEST_CRASH_PIPELINE=worker
echo "  step 8 fault 1: '$res' crashed=$crashed hits=$hits alive=$alive"
[ "$hits" = 0 ] || bad="$bad hit-after-one"
pair
echo "  step 8 after one: '$res' hits=$hits"
[ "$(echo $res | cut -d' ' -f2)" = real ] && [ "$hits" = 0 ] || bad="$bad condemned-after-one"
rm -f "$work/c/stuck-pipelines.2" # the pipeline itself is asked again, so the driver faults once more
pair VKBRIDGE_TEST_CRASH_PIPELINE=worker
echo "  step 8 fault 2: '$res' crashed=$crashed alive=$alive"
pair
echo "  step 8 after two: '$res' hits=$hits"
[ "$(echo $res | cut -d' ' -f2)" = standin ] && [ "$hits" = 1 ] || bad="$bad not-condemned-after-two"
step $([ -z "$bad" ] && echo 0 || echo 1) "a suspect of one compiler-thread fault is not condemned, of two it is$bad"

[ -n "$KEEP" ] && { k=$(mktemp -d); cp "$work"/*.log "$k"/ 2>/dev/null; echo "kept $k"; }
if [ $fails = 0 ]; then echo "OK: 8 steps"; else echo "FAILED: $fails of 8 steps"; exit 1; fi
