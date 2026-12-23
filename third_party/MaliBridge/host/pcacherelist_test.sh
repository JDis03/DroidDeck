#!/bin/bash
# PCGEN / RELIST: a program file whose list (<name>.keys) is PARTIAL and names OTHER pipelines than
# the ones the program makes, while the file holds the program's pipelines (Steam's pre-caching, earlier sessions): the driver finds
# them, its cache data does not grow, and save_body() wrote nothing - the list included - so it never named the program's own keys
# and VKBRIDGE_LAZY_PIPES=1 (the partial-list fix's pkeys) deferred only in-session repeats. G720 tablet RE8: file 340852 KB of
# a 360 MB limit, list 17392 keys from 02:28, learn session 'found 14493 (14455 repeats), new 17354', 0 'pipeline cache saved'
# lines; session 2 'new 3155 of 3433'. Past the limit (full) nothing is saved either: same end.
# VKBRIDGE_PCACHE_RELIST=1 (with VKBRIDGE_LAZY_PIPES=1): keys first built under VKBRIDGE_PCACHE_SLOW_MS are taken as found and a
# save that writes no data (nothing grew, or full) rewrites only the list: still partial, the old keys kept, the .vkpc untouched.
# Servers of their own on lavapipe as in lazypartial_test.sh; the learned list is replaced by a PARTIAL one of 600 unknown keys
# (more than the program's ~443) for the same .vkpc (its header's file identity kept):
#   1  learn: a whole list of the program's keys
#   (VKBRIDGE_TEST_PCACHE_HELD: the imitated driver holds the program's pipelines, so they add no growth; lavapipe's own data is a header)
#   2  switch off, nothing grows: the list stays the 600 unknown keys (as before)
#   3  RELIST, nothing grows: the line, the list names the 600 + the program's keys, still partial, the .vkpc the same file
#   4  the next session on it defers as with a whole list (>= 420), and finds the program's keys in the count
#   5  RELIST, full (imitated growth over a tiny limit): the full warning, and the list still learns the found keys
#   6  RELIST, every build slow (VKBRIDGE_PCACHE_SLOW_MS=0.0001: a compile, not a find): no key is named (a deferred create
#      must never turn into a compile at its bind)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-relist-$$.sock
icd=${VKB_LVP_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; rm -f "$sock"; }
trap 'stop; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
start() {
  local c=$1 l=$2; shift 2
  rm -f "$sock"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_LAZY_PIPES -u VKBRIDGE_ASYNC_COMPILE -u VKBRIDGE_SHARE_PIPES \
      -u VKBRIDGE_PCACHE_RELIST \
      VKBRIDGE_FAKE_MISSING=bc VKBRIDGE_FAKE_DRIVER_VERSION='r44p1@Mali-G720-Immortalis MC12' VKBRIDGE_TEST_PCACHE_GROW=${GROW:-1} \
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
keysof() { local b; b=$(ls "$1"/*.bound 2>/dev/null | head -1); echo "${b%.bound}.keys"; }
kflags() { [ -f "$1" ] && od -An -tu4 -j12 -N4 "$1" | tr -d ' ' || echo none; }
kn() { [ -f "$1" ] && echo $(( ($(stat -c %s "$1") - 56) / 8 )) || echo none; }  # pc_keyhdr is 56 bytes
ino() { stat -c '%i %s' "${1%.keys}.vkpc" 2>/dev/null; }
# a PARTIAL list of 600 keys none of the program makes, for the same .vkpc (the header's identity kept), put in place by a rename
mkunknown() {
  python3 -I -c '
import os, struct, sys
k = sys.argv[1]
h = bytearray(open(k, "rb").read(56))
struct.pack_into("<I", h, 12, struct.unpack_from("<I", h, 12)[0] | 1)
struct.pack_into("<Q", h, 48, 600)
body = b"".join(struct.pack("<Q", 0x5eed000000000001 + i * 0x9E3779B97F4A7C15 % (1 << 63) | 1) for i in range(600))
open(k + ".new", "wb").write(bytes(h) + body)
os.rename(k + ".new", k)' "$1"
}
slow=VKBRIDGE_PCACHE_SLOW_MS=100000

# 1 learn
start $work/c0 $work/learn.log VKBRIDGE_LAZY_PIPES=1 $slow
check learn learn
k0=$(keysof $work/c0); n0=$(kn "$k0")
[ $rc = 0 ] && [ "$(kflags "$k0")" = 0 ] && [ "$n0" -ge 440 ]
step $? "learn: a whole list of $n0 keys (flags $(kflags "$k0"); rc $rc)"
# the imitated driver holds the program's pipelines in the file (the learned whole list), the file's list names others
held="VKBRIDGE_TEST_PCACHE_HELD=$work/held.keys"; cp "$k0" $work/held.keys
for d in off on full slowb; do cp -al $work/c0 $work/c-$d; mkunknown "$(keysof $work/c-$d)"; done
ku=$(keysof $work/c-on)
[ "$(kflags "$ku")" = 1 ] && [ "$(kn "$ku")" = 600 ] && [ "$(kn "$k0")" = "$n0" ]
step $? "the copies' lists: partial, 600 unknown keys (flags $(kflags "$ku"), $(kn "$ku") keys; the learned one still $(kn "$k0"))"

# 2 switch off, nothing grows: as before
ko=$(keysof $work/c-off)
start $work/c-off $work/off.log VKBRIDGE_LAZY_PIPES=1 $held $slow
check off lazy; r2=$rc
[ $r2 = 0 ] && grep -q 'its list is partial' $work/off.log && [ "$(kn "$ko")" = 600 ] && ! grep -q 'its list now names' $work/off.log
step $? "switch off: the list stays the 600 unknown keys ($(kn "$ko"); rc $r2)"

# 3 RELIST, nothing grows
v0=$(ino "$ku")
start $work/c-on $work/on.log VKBRIDGE_LAZY_PIPES=1 VKBRIDGE_PCACHE_RELIST=1 $held $slow
check on lazy; r3=$rc
ln=$(grep -o 'its list now names .*' $work/on.log | tail -1)
[ $r3 = 0 ] && [ -n "$ln" ] && [ "$(kflags "$ku")" = 1 ] && [ "$(kn "$ku")" -ge $((600 + 440)) ] && [ "$(ino "$ku")" = "$v0" ]
step $? "RELIST, nothing grows: the list names $(kn "$ku") keys (600 + the program's), partial (flags $(kflags "$ku")), the .vkpc the same ($(ino "$ku") vs $v0): ${ln:-no line}"

# 4 the next session on it
start $work/c-on $work/on2.log VKBRIDGE_LAZY_PIPES=1 VKBRIDGE_PCACHE_RELIST=1 $held $slow
check on2 lazy; r4=$rc
l4=$(lazyline on2); c4=$(countline on2)
d4=$(echo "$l4" | grep -oE ' creates \([0-9]+ deferred' | grep -oE '[0-9]+')
[ $r4 = 0 ] && [ "${d4:-0}" -ge 420 ]
step $? "the next session defers ${d4:-0} (>= 420, as with a whole list; rc $r4): ${l4:-no lazy line}"

# 5 RELIST past the limit (full)
kf=$(keysof $work/c-full)
GROW=100 start $work/c-full $work/full.log VKBRIDGE_LAZY_PIPES=1 VKBRIDGE_PCACHE_RELIST=1 VKBRIDGE_PCACHE_MAX_MB=0.01 VKBRIDGE_PCACHE_OVER_X=1 VKBRIDGE_PCACHE_GEN_MIN=100000 $slow
check full lazy; r5=$rc
[ $r5 = 0 ] && grep -q 'over the .* limit for one program' $work/full.log && [ "$(kn "$kf")" -ge $((600 + 440)) ] && [ "$(kflags "$kf")" = 1 ]
step $? "RELIST, full: the full warning, and the list names $(kn "$kf") keys (flags $(kflags "$kf"); rc $r5)"

# 6 RELIST, every build slow: nothing named
ks=$(keysof $work/c-slowb)
start $work/c-slowb $work/slowb.log VKBRIDGE_LAZY_PIPES=1 VKBRIDGE_PCACHE_RELIST=1 VKBRIDGE_PCACHE_SLOW_MS=0.0001 $held
check slowb lazy; r6=$rc
[ $r6 = 0 ] && [ "$(kn "$ks")" = 600 ] && ! grep -q 'its list now names' $work/slowb.log
step $? "RELIST, every build a compile (slow): no key named, the list stays 600 ($(kn "$ks"); rc $r6)"

[ $fails = 0 ] && echo "OK: 7 steps (RELIST: a partial list learns the program's found keys)" || { echo "FAILED: $fails of 7 steps (KEEP=1 keeps $work)"; exit 1; }
