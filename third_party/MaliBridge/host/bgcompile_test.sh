#!/bin/bash
# Background pipeline compiles (our DXVK state cache's replay threads, named mb-statecache-<n>) next to a game's own compiles, with the
# compile gate down to one slot (VKBRIDGE_COMPILE_THREADS=1, what a phone with little free memory gets) and every compile held in the gate
# for MS ms (VKBRIDGE_TEST_COMPILE_MS), tests/bgcompile_check.c (4 background threads, then 10 game creates on 'dxvk-cs'):
#   1  control: the 4 threads named worker-<n> (other game threads): the game's creates queue behind them as before:
#      mean >= 1.6 x MS, max >= 3 x MS (the check can show the wait it is about);
#   2  named mb-statecache-<n>: the server says so for their connections; the game's creates wait at most for the one background
#      compile already in the driver: max <= 2 x MS + 40, mean <= 1.4 x MS; every background create still made;
#   3  the same with VKBRIDGE_STATECACHE_BG=0: said once, and the game waits as in 1;
#   4  the server is alive and logged no protocol errors.
# Prints one line per step (with the numbers) and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bgc-$$.sock
log=$work/server.log
MS=60
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE -u VKBRIDGE_HITCH_MS \
      -u VKBRIDGE_ASYNC_COMPILE -u VKBRIDGE_ASYNC_COMPILE_IMITATE_MS -u VKBRIDGE_COMPILE_THREADS -u VKBRIDGE_STATECACHE_BG \
      VKBRIDGE_PROBE_BUDGET_S=0 "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.05; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_HITCH_MS
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# run <tag> <bg name prefix> <env lines...>: $rc; $work/<tag>.log the check's output, $work/<tag>.srv its server lines
run() {
  local tag=$1 name=$2; shift 2
  printf '%s\n' VKBRIDGE_COMPILE_THREADS=1 VKBRIDGE_TEST_COMPILE_MS=$MS "$@" > "$cache/env"
  local l; l=$(wc -l < "$log")
  timeout 120 "$out/bgcompile_check" --bg 4 --game 10 --bg-name "$name" --tag "$tag" > "$work/$tag.log" 2>&1
  rc=$?
  sleep 0.3
  tail -n +$((l+1)) "$log" > "$work/$tag.srv"
}
gval() { grep "^game $1 " "$work/$1.log" | grep -o " $2=[0-9-]*" | cut -d= -f2; }
bval() { grep "^bg $1 " "$work/$1.log" | grep -o " $2=[0-9]*" | cut -d= -f2; }
line() { echo "$1: game mean $(gval $1 mean_ms) ms max $(gval $1 max_ms) ms; background creates $(bval $1 creates) (failed $(bval $1 failed)); $(tail -1 "$work/$1.log")"; }
proof() { grep -q "every pipeline compile held $MS ms in the compile gate" "$log"; }

start
# 1 control
run ctl worker-
m=$(gval ctl mean_ms) x=$(gval ctl max_ms)
[ $rc = 0 ] && proof ctl && [ -n "$m" ] && [ "$m" -ge $((MS * 16 / 10)) ] && [ "$x" -ge $((MS * 3)) ] && ! grep -q "background compiles" "$work/ctl.srv"
step $? "control (worker-<n>): $(line ctl)"
# 2 state cache threads
run sc mb-statecache-
m=$(gval sc mean_ms) x=$(gval sc max_ms) c=$(bval sc creates)
[ $rc = 0 ] && proof sc && [ -n "$m" ] && [ "$x" -le $((MS * 2 + 40)) ] && [ "$m" -le $((MS * 14 / 10)) ] && [ "${c:-0}" -ge 4 ] &&
  grep -q "connection of thread mb-statecache-[0-9]*: background compiles" "$work/sc.srv"
step $? "state cache (mb-statecache-<n>): $(line sc)"
grep -m1 "background compiles" "$work/sc.srv" | cut -c1-240 | sed 's/^/       server: /'
# 3 switch off
run off mb-statecache- VKBRIDGE_STATECACHE_BG=0
m=$(gval off mean_ms) x=$(gval off max_ms)
[ $rc = 0 ] && proof off && [ -n "$m" ] && [ "$m" -ge $((MS * 16 / 10)) ] && grep -q "background compiles off (VKBRIDGE_STATECACHE_BG=0)" "$work/off.srv" && ! grep -q "connection of thread mb-statecache-[0-9]*: background compiles" "$work/off.srv"
step $? "VKBRIDGE_STATECACHE_BG=0: $(line off)"
# 4
kill -0 $srv 2>/dev/null && ! grep -qiE "protocol error|malformed|bad message" "$log"
step $? "server alive, no protocol errors"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; [ -n "$KEEP" ] && echo "kept: $work"; exit 1; fi
