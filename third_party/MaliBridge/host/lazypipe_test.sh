#!/bin/bash
# LAZYPIPE: VKBRIDGE_LAZY_PIPES=1 hands out a stand-in for a
# create whose key the pipeline cache already holds and that no earlier session bound (<cache file>.bound), and makes the driver's
# pipeline at its first vkCmdBindPipeline. Servers of their own on lavapipe with the Arm errata layers installed
# (VKBRIDGE_FAKE_DRIVER_VERSION: off-thread makes go through them) and a growing cache imitated (lavapipe's cache data
# is a header: VKBRIDGE_TEST_PCACHE_GROW, else nothing is ever saved). tests/lazypipe_check makes 400 graphics pipelines (G0-G399),
# a derivative D of G9, 40 compute ones, CI (an immutable sampler in its layout) and CL (layout A in the learn step, B after: the
# same key); a create is deferred only when its key + layout fingerprint was made by the driver in an earlier session
# (<cache file>.good); one cache directory learned once, then copied for each step:
#   1  learn  (no .bound yet: nothing deferred): binds G1-G4 + C1; .bound lists those 5 keys
#   2  lazy   binds G1-G8, G12 (its layout destroyed), D, G10 in a secondary, C1: 435 deferred, eager = 5 bound before + 1
#             derivative (flags) + CI (immutable samplers) + CL (not made with layout B before), 7 made (G5-G8, G12, G10, and G9 for D's create), 1 destroyed never made (G11); .bound 11 keys
#             (the 5, G5-G8, G12, G10: a derivative is never deferred, so its key is not learned);
#             the memory line's driver creates = the count mode's less (deferred - made); picture and compute output = count mode's
#   3  latency (VKBRIDGE_LAZY_IMITATE_MS=5): 16 first binds in one command buffer (+ G9, made for D's create: 17 makes): >= 8 made
#             by the scan's threads, the replay's waits under 60 % of the makes' time in all (one after another on the replay thread:
#             100 %); with VKBRIDGE_PCACHE_SLOW_MS=4 every make counts as a compile (now eager next time)
#   4  addendum 2a: pcache's counts do not change because of deferral: 40 found (deferred) + 20 new in one device, over a limit
#             that 40 fit and 60 do not: no new generation (20 new < 40 found), and the next session still finds all 40
#   6  a make that fails (VKBRIDGE_LAZY_IMITATE_FAIL=1: every make fails) drops its key + layout from the made-good set: the next
#      session makes those 17 at their create (16 as bound before, G9 as not made-good)
#   7  the YCbCr refusal shape (ycbcr_swap_test's, desktop driver, VKBRIDGE_FAKE_MISSING=ycbcrcompute): built in session 1 with the
#      swap on, refused in session 2 with it off - the refusal comes back from the create, not a stand-in
#   5  addendum 2e: the async layer's own stand-ins (VKBRIDGE_ASYNC_COMPILE=3, a 50 ms compile imitated) over lazy stand-ins:
#             same picture as the count mode, the 4 bound never-bound-before pipelines made at their first bind
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-lazypipe-$$.sock
icd=${VKB_LVP_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
trap 'stop; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
# start <cache dir> <log> [env...]: a server of its own
start() {
  local c=$1 l=$2; shift 2
  rm -f "$sock"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_LAZY_PIPES -u VKBRIDGE_ASYNC_COMPILE -u VKBRIDGE_SHARE_PIPES \
      VKBRIDGE_FAKE_MISSING=bc VKBRIDGE_FAKE_DRIVER_VERSION='r44p1@Mali-G720-Immortalis MC12' VKBRIDGE_TEST_PCACHE_GROW=${GROW:-1} \
      MESA_SHADER_CACHE_DISABLE=true VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= "$@" \
      "$out/vkbridge-server" --socket "$sock" --log "$l" --cache-dir "$c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
# check <name> <step>: lazypipe_check against the running server, then its end
check() {
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/lazypipe_check" "$2" >"$work/$1.out" 2>&1; rc=$?
  for _ in $(seq 50); do grep -q 'pipeline cache .* this session' "$work/$1.log" && break; sleep 0.1; done
  sleep 0.5; stop
}
lazyline() { grep -o 'lazy pipelines, device [0-9]*: .*(device end)' "$work/$1.log" | tail -1; }
has() { echo "$1" | grep -q -- "$2"; }
made() { grep -o 'pipelines +[0-9]* ([0-9]*' "$work/$1.log" | sed 's/.*(//' | sort -n | tail -1; }
nbound() { local f; f=$(ls "$1"/*.bound 2>/dev/null | head -1); [ -f "$f" ] && echo $(( ($(stat -c %s "$f") - 24) / 8 )) || echo none; }
hashes() { grep -E '^(image|compute) ' "$work/$1.out" | tr '\n' ' '; }

# a lavapipe make (an LLVM compile even when found) may take over 20 ms: no make counts as a compile in steps 1, 2 and 5
slow=VKBRIDGE_PCACHE_SLOW_MS=100000
# 1 learn
start $work/c0 $work/learn.log VKBRIDGE_LAZY_PIPES=1 $slow
check learn learn
fr=$(grep -c '^failreq' "$work/learn.out"); ncr=$((443 + fr))
l=$(lazyline learn); nb=$(nbound $work/c0)
[ $rc = 0 ] && has "$l" ": $ncr creates (0 deferred;" && [ "$nb" = 5 ]
step $? "learn: nothing deferred without a bind history, .bound lists the 5 bound ($nb; rc $rc): ${l:-no lazy line}"
# hard links: the .keys list names its .vkpc by inode (a copy would have no list); saves and writes replace files by a rename
for d in lazy count lat al ac fail; do cp -al $work/c0 $work/c-$d; done

# 2 lazy vs the count mode
start $work/c-lazy $work/lazy.log VKBRIDGE_LAZY_PIPES=1 $slow
check lazy lazy; rl=$rc
start $work/c-count $work/count.log $slow
check count lazy; rc0=$rc
l=$(lazyline lazy); ml=$(made lazy); m0=$(made count); nb=$(nbound $work/c-lazy)
[ $rl = 0 ] && has "$l" ": $ncr creates (435 deferred; $((8 + fr)) eager: bound before 5, new 0, app cache 0, flags/structures $((1 + fr)), replay thread 0, no bind history yet 0, other 0, immutable samplers 1, not made with this layout before 1)"
step $? "lazy: 435 deferred, eager = 5 bound before + derivative${fr:+ + fail-on-compile-required} + immutable sampler + layout B (rc $rl): ${l:-no lazy line}"
has "$l" "; 7 made at first bind" && has "$l" "; 1 destroyed never made"
step $? "lazy: 7 made (G5-G8, G12, G10 in a secondary, G9 for its derivative), G11 destroyed never made"
[ -n "$ml" ] && [ -n "$m0" ] && [ $((m0 - ml)) = $((435 - 7)) ]
step $? "lazy: driver creates (memory line) $ml vs the count mode's $m0: $((${m0:-0} - ${ml:-0})) fewer = deferred - made (428)"
[ $rl = 0 ] && [ $rc0 = 0 ] && [ -n "$(hashes lazy)" ] && [ "$(hashes lazy)" = "$(hashes count)" ] && ! grep -q '(0 pixels drawn)' "$work/lazy.out"
step $? "lazy: picture and compute output as in the count mode ($(hashes lazy)| count: $(hashes count))"
[ "$nb" = 11 ]
step $? "lazy: .bound now lists 11 (the 5, G5-G8, G12, G10): $nb"

# 3 first-bind latency
start $work/c-lat $work/lat.log VKBRIDGE_LAZY_PIPES=1 VKBRIDGE_LAZY_IMITATE_MS=5 VKBRIDGE_PCACHE_SLOW_MS=4
check lat latency
l=$(lazyline lat)
s=$(echo "$l" | grep -o '[0-9]* made by the scan.s threads' | grep -o '^[0-9]*'); w=$(echo "$l" | grep -o 'replay waits [0-9.]* ms in all' | grep -oE '[0-9.]+')
t=$(echo "$l" | grep -oE 'ms, [0-9.]+ ms in all;' | grep -oE '[0-9.]+ ms in' | grep -oE '[0-9.]+')
[ $rc = 0 ] && has "$l" "; 17 made at first bind" && [ "${s:-0}" -ge 8 ] && awk -v w="${w:-999}" -v t="${t:-0}" 'BEGIN { exit !(t >= 80 && w < 0.6 * t) }'
step $? "latency: 16 first binds, ${s:-?} made by the scan's threads, the replay waited ${w:-?} ms of ${t:-?} ms of makes (< 60 %; rc $rc): ${l:-no lazy line}"
has "$l" "; 17 compiled = slow, now eager next time"
step $? "latency: makes over VKBRIDGE_PCACHE_SLOW_MS count as compiles (into the bind history)"

# 4 addendum 2a: the new-generation rule as without deferral
c4=$work/c4; l4=$work/gen.log
envs="VKBRIDGE_PCACHE_MAX_MB=0.005722 VKBRIDGE_PCACHE_OVER_X=1 VKBRIDGE_PROBE=0"
pc() { SteamAppId=4290 VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/pcache_check" "$@" >>$work/gen.out 2>&1; }
GROW=100 start $c4 $work/gen1.log VKBRIDGE_LAZY_PIPES=1 $envs; pc --first 0 --count 40; r1=$?; sleep 1; stop
# pcache_check binds nothing, and a device that bound nothing writes no bind history (lazylearn_test): a 1-key history (a key
# no create here has) stands for an earlier session's binds, so session 2 is not a learning one
v4=$(ls $c4/*steam4290*.vkpc 2>/dev/null | head -1)
[ -n "$v4" ] && { printf 'VKBLZBD1\001\000\000\000\000\000\000\000\001\000\000\000\000\000\000\000'; printf '\021\042\063\104\125\146\167\210'; } >"${v4%.vkpc}.bound"
GROW=100 start $c4 $work/gen2.log VKBRIDGE_LAZY_PIPES=1 $envs; pc --first 0 --count 40 --then 20; r2=$?; sleep 1; stop
GROW=100 start $c4 $work/gen3.log $envs; pc --first 0 --count 40; r3=$?; sleep 1; stop
l=$(grep -o 'lazy pipelines, device [0-9]*: .*(device end)' $work/gen2.log | tail -1)
[ $r1 = 0 ] && [ $r2 = 0 ] && has "$l" ": 60 creates (40 deferred;" && ! grep -q 'a new generation' $work/gen2.log &&
  grep -q 'steam4290.vkpc this session: 40 listed at the start, 40 of them found, 20 new' $work/gen2.log
step $? "generations: 40 deferred + 20 new: no new generation, pcache counts 40 found ($(grep -o 'steam4290.vkpc this session: [^;]*' $work/gen2.log | tail -1)): ${l:-no lazy line}"
[ $r3 = 0 ] && grep -q 'steam4290.vkpc this session: 40 listed at the start, 40 of them found, 0 new' $work/gen3.log
step $? "generations: the next session still finds the 40 deferred keys ($(grep -o 'steam4290.vkpc this session: [^;]*' $work/gen3.log | tail -1))"

# 5 addendum 2e: async stand-ins over lazy stand-ins
start $work/c-al $work/al.log VKBRIDGE_LAZY_PIPES=1 VKBRIDGE_ASYNC_COMPILE=3 VKBRIDGE_ASYNC_COMPILE_IMITATE_MS=50 $slow
check al async; ra=$rc
start $work/c-ac $work/ac.log VKBRIDGE_ASYNC_COMPILE=3 VKBRIDGE_ASYNC_COMPILE_IMITATE_MS=50 $slow
check ac async; rb=$rc
l=$(lazyline al); bg=$(grep -o 'async compile, device [0-9]*: [0-9]* pipelines in the background' $work/al.log | tail -1 | grep -oE '[0-9]+ pipelines' | grep -oE '[0-9]+')
[ $ra = 0 ] && [ $rb = 0 ] && has "$l" ": 12 creates (8 deferred;" && has "$l" "; 4 made at first bind" && [ "${bg:-0}" -ge 1 ] &&
  [ -n "$(hashes al)" ] && [ "$(hashes al)" = "$(hashes ac)" ]
step $? "async + lazy: ${bg:-0} async stand-ins, picture as the count mode's ($(hashes al)| $(hashes ac)): ${l:-no lazy line}"

# 6 a failed make leaves the made-good set
start $work/c-fail $work/failA.log VKBRIDGE_LAZY_PIPES=1 VKBRIDGE_LAZY_IMITATE_FAIL=1 $slow
check failA latency; ra=$rc; la=$(lazyline failA)
start $work/c-fail $work/failB.log VKBRIDGE_LAZY_PIPES=1 $slow
check failB latency; rb=$rc; lb=$(lazyline failB)
[ $ra = 0 ] && has "$la" "; 17 made at first bind" && has "$la" ", 17 failed" && has "$la" "17 dropped after a failed make"
step $? "failed makes: 17 failed, dropped from the made-good set (rc $ra): ${la:-no lazy line}"
# G20-G35 were bound (their binds failed): bound before now (made at their create, that rule first); G9 (made for D, never bound)
# is out of the made-good set; CL was made with layout B in session A: made-good now, deferred
[ $rb = 0 ] && has "$lb" "(419 deferred; $((24 + fr)) eager: bound before 21," && has "$lb" "not made with this layout before 1)" && ! has "$lb" "failed (their draws left out)"
step $? "failed makes: the next session makes them at their create (rc $rb): ${lb:-no lazy line}"

# 7 the YCbCr refusal shape
yc=$work/cy; yl() { grep -c 'compute pipeline failed' "$work/$1.log"; }
ystart() { local l=$1; shift; rm -f "$sock"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_LAZY_PIPES -u VKBRIDGE_SPIRV_FIX -u VKBRIDGE_YCBCR_SWAP VKBRIDGE_LAZY_PIPES=1 \
      VKBRIDGE_FAKE_MISSING=ycbcrcompute VK_DRIVER_FILES=${VKB_RADV_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= "$@" \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$l.log" --cache-dir "$yc" >/dev/null 2>&1 &
  srv=$!; for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done; }
ycheck() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/ycbcr_compute_check" "$@" >"$work/y.out" 2>&1; rc=$?; sleep 0.5; stop; }
ystart y1 VKBRIDGE_YCBCR_SWAP=1; ycheck; r1=$rc
ystart y2 VKBRIDGE_YCBCR_SWAP=1; ycheck; r2=$rc
ystart y3 VKBRIDGE_YCBCR_SWAP=0; ycheck --expect-fail; r3=$rc
if [ $r1 = 77 ]; then echo "  skip YCbCr refusal shape: $(tail -1 $work/y.out)"
else
  [ $r1 = 0 ] && [ $r2 = 0 ] && [ $r3 = 0 ] && [ "$(yl y3)" -ge 1 ]
  step $? "YCbCr refusal: built twice with the swap on (rc $r1 $r2), refused at its create with it off (rc $r3; $(yl y3) failure line(s)): $(grep -o 'lazy pipelines, device [0-9]*: .*(device end)' $work/y3.log | tail -1 | cut -c1-260)"
fi

[ $fails = 0 ] && echo "OK: 15 steps (lazy pipelines: deferred at create, made at first bind)" || { echo "FAILED: $fails of 15 steps (KEEP=1 keeps $work)"; exit 1; }
