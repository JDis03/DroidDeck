#!/bin/bash
# The compute stand-in's pool (server_guard.c, the stand-in): a vkd3d-proton device keeps a few empty compute
# pipelines made ahead, so a compute create the guard failed gets its stand-in without a driver call on the calling
# thread, and a caller interrupted by the compile watchdog gives its compile-gate slot back before any fallback or
# stand-in work. The device (G720 tablet, Mali-G720, RE Village, a 0.3 s limit): after three interrupts the stand-in's own
# driver compile never came back (behind an interrupted compile stopped in the driver), each such caller kept its gate
# slot, and the game's next creates waited at the gate for good. The stand-ins that never came back were those whose own
# shader's compile, on the game's pipeline layout, was stopped in the driver. Imitated with VKBRIDGE_TEST_STANDIN_BLOCK=1
# (a stand-in's driver compile waits while a held compile runner names its pipeline layout; =any: while any runner is
# held). Lavapipe only (spins, stopped runners, faults).
#   1  =spin, the block (=1), VKBRIDGE_COMPILE_THREADS=1: A (the interrupted create) and B (a normal create from another
#      thread 0.2 s later) both return within 8 s; A VK_SUCCESS with a dispatch that runs and writes nothing, B builds and
#      computes right; the stand-in line says 'from the pool'; C (a normal create after them) returns: the gate holds no
#      slot of A's; no 'compile gate: ... below 0' line (no double leave)
#   1b the gate alone: =spin, the block =any (every stand-in driver compile waits) and the pool off (VKBRIDGE_STANDIN_POOL=0,
#      the old inline stand-in): A hangs (as the device), but B and C return: A gave its slot back at the interrupt
#   2  =1 (a contained crash), vkd3d: A's stand-in from the pool, B and C build; the device goes: the pool line at its end
#      says every pipeline the pool made and did not give out was destroyed there, and the gate holds 0
#   3  the same with engine DXVK: no pool (no stand-in, no pool line), A fails as before
# The park floor (PARKFLOOR, the G720 tablet's T7 run at a 0.3 s limit: healthy compiles still busy at 0.6 s were stopped for good,
# never let go, the held runners reached 8 and two compiles on the calling thread then never came back):
#   4  =slow 1.2 s at a 0.3 s limit (a compile that finishes): A gets the stand-in, its runner is NOT stopped; it ends in the
#      driver ('ended in the driver after') and the held count is back to 0
#   5  =spin at a 0.3 s limit, VKBRIDGE_COMPILE_PARK_FLOOR_S=2: still stopped for good, but only after >= 2 s busy
#   6  =spin at a 0.3 s limit, the DEFAULT floor (20 s): stopped for good after >= 20 s busy, the park line shows the held
#      count, no contained crash, the server alive (the runner path takes no jump)
#   7  VKBRIDGE_COMPILE_HELD_MAX=1, =spin at 0.3 s: A's runner is held; C (a normal compute create after A and B) is not
#      compiled on its calling thread: the pool stand-in at once ('every compile runner held')
#   8  the default limit (no VKBRIDGE_COMPILE_TIMEOUT_S), =slow 1.2 s: built as before (no interrupt, no stand-in); the
#      runners line gives the floor (20 s)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=/usr/share/vulkan/icd.d/lvp_icd.json
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-standpool-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
[ -f "$icd" ] || { echo "FAILED: no lavapipe ($icd)"; exit 1; }
start() { # start <name> [env...]
  local d=$work/$1; shift; stop; rm -f "$sock"; mkdir -p "$d/c"; sess=$d
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_COMPUTE_STANDIN "$@" VKBRIDGE_PROBE=0 \
      VKBRIDGE_COMPILE_WARN_S=10 VK_DRIVER_FILES=$icd VK_ICD_FILENAMES=$icd \
      "$out/vkbridge-server" --socket "$sock" --log "$d/vkbridge-server.log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { CRASH_CHECK_ENGINE=$1 timeout 120 "$out/crash_contain_check" --standpool >"$sess/client.out" 2>&1; rc=$?; sleep ${2:-1}; alive=0; kill -0 $srv 2>/dev/null && alive=1; stop; log="$sess/vkbridge-server.log"; }
res() { grep -o "^RESULT $1 [a-z]*" "$sess/client.out" | awk '{print $3}'; }
disp() { sed -n "s/^RESULT $1 returned \(-*[0-9]*\) dispatch \(-*[0-9]*\) .*/\1:\2/p" "$sess/client.out"; }
said() { echo "A=$(res A)/$(disp A) B=$(res B)/$(disp B) C=$(res C)/$(disp C) rc=$rc"; }
pool_line() { grep -o "compute stand-in pool: device [0-9]*: .*" "$log" | head -1; }
# 1
start spin VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_TEST_STANDIN_BLOCK=1 VKBRIDGE_COMPILE_THREADS=1 VKBRIDGE_COMPILE_TIMEOUT_S=0.5
run vkd3d
pl=$(grep -c "compute stand-in: compute stage h-[0-9a-f]* failed by the guard (a time-out or a listed suspect) on device [0-9]* (from the pool)" "$log")
[ $rc = 0 ] && [ "$(disp A)" = 0:2 ] && [ "$(disp B)" = 0:1 ] && [ "$(disp C)" = 0:1 ] && [ "$pl" = 1 ] &&
  [ "$(grep -c 'TIMED OUT' "$log")" -ge 1 ] && ! grep -q "compile gate: .*below 0" "$log"
step $? "1 interrupted create, stand-in blocked in the driver: $(said); 'from the pool' lines $pl (want 1), $(grep -c 'TIMED OUT' "$log") interrupted, $(grep -c 'stopped where it is for good' "$log") stopped"
# 1b
start gate VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_TEST_STANDIN_BLOCK=any VKBRIDGE_STANDIN_POOL=0 VKBRIDGE_COMPILE_THREADS=1 VKBRIDGE_COMPILE_TIMEOUT_S=0.5
run vkd3d
[ $rc = 3 ] && [ "$(res A)" = hung ] && [ "$(disp B)" = 0:1 ] && [ "$(disp C)" = 0:1 ] && ! grep -q "compile gate: .*below 0" "$log" &&
  ! grep -q "(from the pool)" "$log"
step $? "1b the gate alone (stand-in blocked, pool off): $(said) (want A hung, B and C built)"
# 2
start crash VKBRIDGE_TEST_CRASH_PIPELINE=1
run vkd3d
pl=$(grep -c "compute stand-in: compute stage h-[0-9a-f]* failed by the guard (a contained driver crash) on device [0-9]* (from the pool)" "$log")
p=$(pool_line)
mk=$(echo "$p" | sed -n 's/.* \([0-9]*\) made, .*/\1/p'); gv=$(echo "$p" | sed -n 's/.* \([0-9]*\) given out, .*/\1/p')
ds=$(echo "$p" | sed -n 's/.* \([0-9]*\) destroyed at its end.*/\1/p'); gt=$(echo "$p" | sed -n 's/.*the compile gate holds \([0-9-]*\).*/\1/p')
[ $rc = 0 ] && [ "$(disp A)" = 0:2 ] && [ "$(disp B)" = 0:1 ] && [ "$(disp C)" = 0:1 ] && [ "$pl" = 1 ] && [ -n "$mk" ] && [ "$gv" = 1 ] &&
  [ "$ds" = $((mk - gv)) ] && [ "$gt" = 0 ] && grep -q "^RESULT end" "$sess/client.out"
step $? "2 contained crash: $(said); 'from the pool' lines $pl (want 1); pool: made $mk given $gv destroyed $ds (want made-given), gate $gt (want 0)"
# 3
start dxvk VKBRIDGE_TEST_CRASH_PIPELINE=1
run DXVK
[ $rc = 0 ] && [ "$(disp A | cut -d: -f1)" = -3 ] && [ "$(disp B)" = 0:1 ] && ! grep -q "compute stand-in" "$log"
step $? "3 DXVK: no pool, fails as before: $(said); stand-in/pool lines $(grep -c 'compute stand-in' "$log") (want 0)"
# 4
start slow VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=1.2 VKBRIDGE_COMPILE_TIMEOUT_S=0.3
run vkd3d 2
ended=$(grep -c 'ended in the driver after' "$log"); parked=$(grep -c 'stopped where it is for good' "$log")
heldl=$(grep 'ended in the driver after' "$log" | tail -1 | sed -n 's/.*; \([0-9]*\) runner(s) held now.*/\1/p')
[ $rc = 0 ] && [ "$(disp A)" = 0:2 ] && [ "$(disp B)" = 0:1 ] && [ "$(disp C)" = 0:1 ] && [ "$ended" -ge 1 ] && [ "$parked" = 0 ] && [ "$heldl" = 0 ]
step $? "4 a 1.2 s busy compile at a 0.3 s limit is not stopped: $(said); ended $ended (want >=1), stopped $parked (want 0), held after the last end '${heldl}' (want 0)"
# 5
start floor2 VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_COMPILE_TIMEOUT_S=0.3 VKBRIDGE_COMPILE_PARK_FLOOR_S=2
run vkd3d 2
pk=$(grep -m1 'still busy in the driver after' "$log" | sed -n 's/.*still busy in the driver after \([0-9.]*\) s.*/\1/p')
[ $rc = 0 ] && [ "$(disp A)" = 0:2 ] && [ -n "$pk" ] && awk -v p="$pk" 'BEGIN { exit !(p >= 2.0) }' && grep -q 'compile runners: .*stopped for good only past 2.0 s busy' "$log"
step $? "5 a spin at 0.3 s with a 2 s floor: $(said); first stop after '${pk}' s (want >= 2.0)"
# 6
t6=$(date +%s.%N)
start floor20 VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_COMPILE_TIMEOUT_S=0.3
CRASH_CHECK_ENGINE=vkd3d timeout 120 "$out/crash_contain_check" --standpool >"$sess/client.out" 2>&1; rc=$?
sleep "$(awk -v t0="$t6" -v now="$(date +%s.%N)" 'BEGIN { d = t0 + 24 - now; print (d > 0 ? d : 0) }')"
alive=0; kill -0 $srv 2>/dev/null && alive=1; stop; log="$sess/vkbridge-server.log"
pk=$(grep -m1 'still busy in the driver after' "$log" | sed -n 's/.*still busy in the driver after \([0-9.]*\) s.*/\1/p')
ph=$(grep -m1 'still busy in the driver after' "$log" | sed -n 's/.*; \([0-9]*\) runner(s) held).*/\1/p')
cr=$(grep -c 'CONTAINED\|crashed with signal' "$log")
[ $rc = 0 ] && [ "$(disp A)" = 0:2 ] && [ "$(disp B)" = 0:1 ] && [ -n "$pk" ] && awk -v p="$pk" 'BEGIN { exit !(p >= 20.0) }' && [ -n "$ph" ] && [ "$ph" -ge 1 ] &&
  [ "$cr" = 0 ] && [ "$alive" = 1 ] && grep -q 'compile runners: .*stopped for good only past 20.0 s busy' "$log"
step $? "6 a spin at 0.3 s, the default floor: $(said); first stop after '${pk}' s (want >= 20) with '${ph}' held, crashes $cr, alive $alive ($(awk -v t0="$t6" -v now="$(date +%s.%N)" 'BEGIN { printf "%.0f", now - t0 }') s)"
# 7
start heldmax VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_COMPILE_TIMEOUT_S=0.3 VKBRIDGE_COMPILE_HELD_MAX=1
run vkd3d
nf=$(grep -c 'compute stand-in: compute stage h-[0-9a-f]* failed by the guard (every compile runner held) on device [0-9]* (from the pool)' "$log")
[ $rc = 0 ] && [ "$(disp A)" = 0:2 ] && [ "$(disp B)" = 0:1 ] && [ "$(disp C)" = 0:2 ] && [ "$nf" -ge 1 ] && grep -q 'not compiled on its calling thread' "$log"
step $? "7 held max 1 reached: C gets the pool stand-in at once: $(said) (want C 0:2); 'every compile runner held' stand-ins $nf"
# 8
start default VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=1.2
run vkd3d
[ $rc = 0 ] && [ "$(disp A)" = 0:1 ] && [ "$(disp B)" = 0:1 ] && [ "$(disp C)" = 0:1 ] && ! grep -q 'TIMED OUT\|compute stand-in:\|stopped where it is' "$log" &&
  grep -q 'compile runners: .*stopped for good only past 20.0 s busy' "$log"
step $? "8 the default limit: a 1.2 s compile builds as before: $(said) (want A 0:1)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
