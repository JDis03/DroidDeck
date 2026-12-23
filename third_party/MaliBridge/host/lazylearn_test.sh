#!/bin/bash
# the partial-list fix 2 (11-22): which session learns, and in-session repeats.
# G925 tablet RE8 learn-try2 (its server log): re8.exe's first device 50 (2212-2246) made 36 pipelines,
# bound none and was destroyed 0.25 s later; at its end it wrote an EMPTY bind history (server_lazypipe.c device end: 'a first
# session writes its (maybe empty) history'), so the game's main device 54 read 'bind history ... (there, 0 keys)' (:2353) and
# never learned: a first session with this build was not fully eager. Its 14,064 deferrals were in-session REPEATS (key + layout
# made by the driver earlier in the same session: a make at the bind is a find). Wanted:
#   1  a device that bound nothing writes no .bound (its made-good set is kept: those are true)
#   2  the next device of the program still learns ('none yet: this session learns', nothing deferred)
#   3  a 0-key .bound (written by the older build, already on devices) reads as none yet
#   4  a first session defers in-session repeats (made-good THIS session) and says how many: 10 of dup's 10, 1 made at its bind
#   5  picture/compute output as the count mode; count mode (switch not 1) unchanged
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-lazylearn-$$.sock
icd=${VKB_LVP_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
trap 'stop; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
start() {
  local c=$1 l=$2; shift 2
  rm -f "$sock"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_LAZY_PIPES -u VKBRIDGE_ASYNC_COMPILE -u VKBRIDGE_SHARE_PIPES \
      VKBRIDGE_FAKE_MISSING=bc VKBRIDGE_FAKE_DRIVER_VERSION='r44p1@Mali-G720-Immortalis MC12' VKBRIDGE_TEST_PCACHE_GROW=1 \
      MESA_SHADER_CACHE_DISABLE=true VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= "$@" \
      "$out/vkbridge-server" --socket "$sock" --log "$l" --cache-dir "$c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
check() {
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/lazypipe_check" "$2" >"$work/$1.out" 2>&1; rc=$?
  for _ in $(seq 50); do grep -q 'pipeline cache .* this session' "$work/$1.log" && break; sleep 0.1; done
  sleep 0.5; stop
}
lazyline() { grep -o 'lazy pipelines, device [0-9]*: .*(device end)' "$work/$1.log" | tail -1; }
countline() { grep -o 'lazy pipelines (count), device [0-9]*: [0-9]* creates: .*(device end)' "$work/$1.log" | sort -t: -k3 -n | tail -1; }
has() { echo "$1" | grep -q -- "$2"; }
hashes() { grep -E '^(image|compute) ' "$work/$1.out" | tr '\n' ' '; }
# the program's list: the .keys beside the .vkpc that lazypipe_check's process name gives (the one with a .bound beside it)
keysof() { local b; b=$(ls "$1"/*.bound 2>/dev/null | head -1); echo "${b%.bound}.keys"; }
kflags() { [ -f "$1" ] && od -An -tu4 -j12 -N4 "$1" | tr -d ' ' || echo none; }
kn() { [ -f "$1" ] && echo $(( ($(stat -c %s "$1") - 56) / 8 )) || echo none; }  # pc_keyhdr is 56 bytes

onl() { grep -o 'lazy pipelines, device [0-9]*: on (VKBRIDGE_LAZY_PIPES=1).*' "$work/$1.log" | tail -1; }
bnd() { ls "$1"/*.bound 2>/dev/null | head -1; }
slow=VKBRIDGE_PCACHE_SLOW_MS=100000

# 1 a short first device that binds nothing (re8.exe's probe device) writes no bind history
start $work/c0 $work/probe.log VKBRIDGE_LAZY_PIPES=1 $slow
check probe probe
l=$(lazyline probe)
[ $rc = 0 ] && has "$l" " creates (0 deferred;" && [ -z "$(bnd $work/c0)" ] && ls $work/c0/*.good >/dev/null 2>&1
step $? "probe device (no binds): nothing deferred, no .bound written ($(bnd $work/c0 | xargs -r stat -c '%s bytes' 2>/dev/null)), its made-good set kept (rc $rc): ${l:-no lazy line}"
cp -al $work/c0 $work/c1

# 2 the game's real device after it still learns
start $work/c0 $work/learn.log VKBRIDGE_LAZY_PIPES=1 $slow
check learn learn
l=$(lazyline learn); o=$(onl learn)
[ $rc = 0 ] && has "$o" "none yet: this session learns" && has "$l" " creates (0 deferred;" && [ -n "$(bnd $work/c0)" ]
step $? "the device after the probe learns: '$(echo "$o" | grep -oE '\(none yet[^)]*\)|\(there[^)]*\)')', nothing deferred, .bound written (rc $rc): ${l:-no lazy line}"

# 3 an empty bind history an older build wrote (0 keys) reads as none: the session learns
b=$(ls $work/c1/*.vkpc | head -1); b=${b%.vkpc}.bound
{ printf 'VKBLZBD1'; printf '\001\000\000\000\000\000\000\000'; printf '\000\000\000\000\000\000\000\000'; } >"$b"
[ "$(stat -c %s "$b")" = 24 ]
step $? "a 0-key .bound made by hand ($(stat -c %s "$b") bytes)"
start $work/c1 $work/learn1.log VKBRIDGE_LAZY_PIPES=1 $slow
check learn1 learn
l=$(lazyline learn1); o=$(onl learn1)
[ $rc = 0 ] && has "$o" "none yet: this session learns" && has "$l" " creates (0 deferred;"
step $? "a 0-key history = none yet: nothing deferred (rc $rc): '$(echo "$o" | grep -oE '\(none yet[^)]*\)|\(there[^)]*\)')' ${l:-no lazy line}"

# 4 in-session repeats on a first session: deferred (the same key + layout made by the driver this session), the bound one made at its bind
start $work/c2 $work/dup.log VKBRIDGE_LAZY_PIPES=1 $slow
check dup dup; rd=$rc
l=$(lazyline dup); o=$(onl dup)
[ $rd = 0 ] && has "$o" "none yet: this session learns" && has "$l" " creates (10 deferred;" && has "$l" "10 in-session repeats" && has "$l" "; 1 made at first bind"
step $? "first session, 10 repeats: 10 deferred as in-session repeats, 1 made at its first bind (rc $rd): ${l:-no lazy line}"
start $work/c3 $work/dupc.log $slow
check dupc dup; rc0=$rc
[ $rd = 0 ] && [ $rc0 = 0 ] && [ -n "$(hashes dup)" ] && [ "$(hashes dup)" = "$(hashes dupc)" ] && ! grep -q '(0 pixels drawn)' "$work/dup.out"
step $? "repeats deferred: picture and compute output as in the count mode ($(hashes dup)| count: $(hashes dupc))"

# 5 count mode: no repeats line, nothing deferred (no change while the switch is not 1)
! grep -q 'in-session repeats' $work/dupc.log && ! grep -q 'lazy pipelines, device [0-9]*: on' $work/dupc.log
step $? "count mode: no lazy layer, no repeats line"

[ $fails = 0 ] && echo "OK: 7 steps (lazy pipelines: who learns, in-session repeats)" || { echo "FAILED: $fails of 7 steps (KEEP=1 keeps $work)"; exit 1; }
