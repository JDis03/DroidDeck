#!/bin/bash
# the partial-list fix: LAZYPIPE on a pipeline cache whose list (<name>.keys) is marked PARTIAL.
# Steam's shader pre-caching (or another file merged in) marks the list partial: the file holds pipelines whose keys are not
# known. server_pcache.c then threw the WHOLE list away at the device's start ('its list is partial ...'), so
# vkb_pcache_lazy_verdict found no key at all and VKBRIDGE_LAZY_PIPES=1 deferred nothing (G720 tablet RE8,
# lowmem2/d1/srv.log:1940 'steam1196590.vkpc has no complete list ... (its list is partial ...)' and :3057 'found 14455, new 17392'
# = only in-session repeats found). And since a session that started with no list writes a partial list again, it stayed so.
# The keys a partial list does name are in the file all the same (a subset): a deferred create's make at its first bind is still a
# find. Servers of their own on lavapipe as in lazypipe_test.sh (same check program, same learn step); the PARTIAL flag is set in
# the learned list's header (pc_keyhdr.flags, byte 12) the way a pre-caching session writes it:
#   1  learn (VKBRIDGE_LAZY_PIPES=1, no .bound yet): nothing deferred, .bound lists 5
#   2  count mode (switch not 1) on the partial list: the server says the list is partial, the count line finds nothing from the
#      file (found = its in-session repeats): what the count mode did before the fix (no change while the switch is not 1)
#   3  lazy on the partial list: 435 deferred, as with a whole list (lazypipe_test step 2), 7 made at first bind, picture and
#      compute output = the count mode's
#   4  the list written after step 3 is still partial (no change to the generation rule) but names the deferred keys too
#   5  the next lazy session on it still defers (the binds of step 3 are bound before now)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-lazypart-$$.sock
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
# set PARTIAL (flags |= 1) in a NEW file put in place by a rename (the cache dirs share the learned files by hard link)
mkpartial() {
  local k=$1 f
  f=$(kflags "$k"); [ "$f" = none ] && return 1
  { head -c 12 "$k"; printf "$(printf '\\%03o\\%03o\\%03o\\%03o' $(( (f | 1) & 255 )) $(( (f >> 8) & 255 )) $(( (f >> 16) & 255 )) $(( (f >> 24) & 255 )))"; tail -c +17 "$k"; } >"$k.new" &&
    mv "$k.new" "$k"
}
slow=VKBRIDGE_PCACHE_SLOW_MS=100000

# 1 learn
start $work/c0 $work/learn.log VKBRIDGE_LAZY_PIPES=1 $slow
check learn learn
fr=$(grep -c '^failreq' "$work/learn.out"); ncr=$((443 + fr))
l=$(lazyline learn); k0=$(keysof $work/c0)
[ $rc = 0 ] && has "$l" ": $ncr creates (0 deferred;" && [ "$(kflags "$k0")" = 0 ] && [ "$(kn "$k0")" -ge 440 ]
step $? "learn: nothing deferred, a whole list of $(kn "$k0") keys (flags $(kflags "$k0"); rc $rc): ${l:-no lazy line}"
for d in count lazy; do cp -al $work/c0 $work/c-$d; mkpartial "$(keysof $work/c-$d)"; done
[ "$(kflags "$(keysof $work/c-lazy)")" = 1 ] && [ "$(kflags "$k0")" = 0 ]
step $? "the copies' lists marked partial (flags $(kflags "$(keysof $work/c-lazy)"), the learned one's still $(kflags "$k0"))"

# 2 count mode on the partial list: as before the fix
start $work/c-count $work/count.log $slow
check count lazy; rc0=$rc
lc=$(countline count)
rp=$(echo "$lc" | grep -oE '[0-9]+ repeats' | grep -oE '[0-9]+'); fd=$(echo "$lc" | grep -oE 'found [0-9]+, new' | head -1 | grep -oE '[0-9]+')
[ $rc0 = 0 ] && grep -q 'its list is partial' $work/count.log && [ -n "$fd" ] && [ "$fd" = "$rp" ]
step $? "count mode on a partial list: nothing found from the file, as before (rc $rc0): ${lc:-no count line}"

# 3 lazy on the partial list
kl=$(keysof $work/c-lazy)
start $work/c-lazy $work/lazy.log VKBRIDGE_LAZY_PIPES=1 $slow
check lazy lazy; rl=$rc
l=$(lazyline lazy)
[ $rl = 0 ] && grep -q 'its list is partial' $work/lazy.log && has "$l" ": $ncr creates (435 deferred;"
step $? "lazy on a partial list: 435 deferred as with a whole list (rc $rl): ${l:-no lazy line}"
has "$l" "; 7 made at first bind" && has "$l" "; 1 destroyed never made"
step $? "lazy on a partial list: 7 made at first bind, G11 destroyed never made"
[ $rl = 0 ] && [ $rc0 = 0 ] && [ -n "$(hashes lazy)" ] && [ "$(hashes lazy)" = "$(hashes count)" ] && ! grep -q '(0 pixels drawn)' "$work/lazy.out"
step $? "lazy on a partial list: picture and compute output as in the count mode ($(hashes lazy)| count: $(hashes count))"

# 4 the list it wrote
[ "$(kflags "$kl")" = 1 ] && [ "$(kn "$kl")" -ge 440 ]
step $? "the list written after it: still partial (flags $(kflags "$kl")) and names the deferred keys too ($(kn "$kl") keys)"

# 5 the next session
start $work/c-lazy $work/lazy2.log VKBRIDGE_LAZY_PIPES=1 $slow
check lazy2 lazy; r2=$rc
l2=$(lazyline lazy2)
d2=$(echo "$l2" | grep -oE ' creates \([0-9]+ deferred' | grep -oE '[0-9]+')
[ $r2 = 0 ] && [ "${d2:-0}" -ge 420 ] && has "$l2" "bound before 11,"
step $? "the next lazy session still defers (${d2:-0}; the 11 bound in step 3 are bound before now; rc $r2): ${l2:-no lazy line}"

[ $fails = 0 ] && echo "OK: 9 steps (lazy pipelines on a partial list)" || { echo "FAILED: $fails of 9 steps (KEEP=1 keeps $work)"; exit 1; }
