#!/bin/bash
# VKBRIDGE_LATE_COMPILE=1 (server_async.c late mode + server_guard.c late threads): a pipeline compile that outlives the
# compile watchdog's limit is not cut. The create returns a stand-in at the limit, the driver keeps compiling on a
# background thread with a long limit (VKBRIDGE_LATE_COMPILE_CAP_S), the draws/dispatches recorded with the stand-in are
# left out, and once the compile ends the real pipeline is used. No fallback starts while the original is still in the
# driver (player G720 God of War: the fallback cascade lost 18 pipelines; Lies of P DX11 on the G925: 2 DXVK compute
# pipelines cut at 20 s = black world). Steps (each a server of its own; lavapipe):
#   1 slow (5 s compile, 2 s limit, late on): both creates come back at ~2 s with a handle, the first use is left out,
#     the use after the compile ends runs the real pipeline; an unmarked pipeline is untouched; 0 interrupts;
#   2 spin (never ends, 1 s limit, cap 4 s): stand-in at ~1 s, every use left out, nothing hangs, no interrupt at the
#     normal limit, the runner is stopped at the cap;
#   3 off (default): as before (the marked compute pipeline fails at the limit).
# 5 why not late (11-20: RE8 had 11,077 of 12,659 creates on the calling thread and the late summary named no
#     reason): no late worker (VKBRIDGE_TEST_LATE_WORKERS=0, test only), slow 5 s, limit 2 s: every create finds every worker
#     busy and compiles on the calling thread; the two marked ones are cut at the limit there (as with late compile off). The
#     device's late summary names the reason ('every worker busy 3') and counts the two that ran past the limit there.
# Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
fails=0
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-late-$$.sock
work=$(mktemp -d)
trap 'rm -rf "$work"; rm -f "$sock"' EXIT
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
boot() { # boot VAR=value...: server + check ${mode:---late}; $work/t.log, $work/server.log
  local srv
  rm -f "$sock" "$work/server.log"
  env "$@" VKBRIDGE_COMPILE_WARN_S=1 VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
  env "$@" VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 150 "$out/crash_contain_check" ${mode:---late} >"$work/t.log" 2>&1
  echo "    check rc $?"
  kill $srv 2>/dev/null; wait $srv 2>/dev/null
  grep '^RESULT' "$work/t.log" | sed 's/^/    /'
}
res() { awk -v k="$1" '$1=="RESULT" && $2==k {print $3}' "$work/t.log"; }
secs() { awk -v k="$1" '$1=="RESULT" && $2==k {print $4}' "$work/t.log"; }
within() { awk -v v="$1" -v lo="$2" -v hi="$3" 'BEGIN{exit !(v!="" && v+0>=lo && v+0<=hi)}'; }
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# 1 slow
rm -rf "$work/c"; bad=
echo "  step 1 (slow 5 s, limit 2 s, late on)"
boot VKBRIDGE_LATE_COMPILE=1 VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=5 VKBRIDGE_COMPILE_TIMEOUT_S=2 CC_LATE_USE_S=9
[ "$(res compute-create)" = ok ] && within "$(secs compute-create)" 1.5 3.5 || bad="$bad compute-create"
[ "$(res compute-use1)" = dropped ] || bad="$bad compute-use1"
[ "$(res graphics-create)" = ok ] && within "$(secs graphics-create)" 1.5 3.5 || bad="$bad graphics-create"
[ "$(res graphics-use1)" = dropped ] || bad="$bad graphics-use1"
[ "$(res plain-create)" = ok ] && within "$(secs plain-create)" 0 1.5 && [ "$(res plain-use)" = ran ] || bad="$bad plain"
[ "$(res compute-use2)" = ran ] || bad="$bad compute-use2"
[ "$(res graphics-use2)" = real ] || bad="$bad graphics-use2"
n=$(grep -c 'TIMED OUT' "$work/server.log"); [ "$n" = 0 ] || bad="$bad interrupts=$n"
n=$(grep -c 'late compile: .*still compiling after .*: stand-in' "$work/server.log"); [ "$n" = 2 ] || bad="$bad standin-lines=$n"
n=$(grep -c 'late compile: .*finished after' "$work/server.log"); [ "$n" = 2 ] || bad="$bad finished-lines=$n"
n=$(grep -c 'late compile: .*first real use' "$work/server.log"); [ "$n" = 2 ] || bad="$bad first-use-lines=$n"
grep -q 'late compile: .*m=5' "$work/server.log" || grep -q ' m=5 ' "$work/c/stuck-pipelines.2" 2>/dev/null || bad="$bad no-m5-record"
grep 'late compile' "$work/server.log" | sed 's/^/    | /' | cut -c1-260
step $([ -z "$bad" ] && echo 0 || echo 1) "slow compile past the limit: stand-in at the limit, uses left out, real pipeline once it ends$bad"

# 2 spin
rm -rf "$work/c"; bad=
echo "  step 2 (spin, limit 1 s, cap 4 s, late on)"
t0=$(date +%s)
boot VKBRIDGE_LATE_COMPILE=1 VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_COMPILE_TIMEOUT_S=1 VKBRIDGE_LATE_COMPILE_CAP_S=4 CC_LATE_USE_S=3
el=$(( $(date +%s) - t0 ))
[ "$(res compute-create)" = ok ] && within "$(secs compute-create)" 0.7 2.5 || bad="$bad compute-create"
[ "$(res compute-use1)" = dropped ] && [ "$(res compute-use2)" = dropped ] || bad="$bad compute-uses"
[ "$(res graphics-create)" = ok ] && within "$(secs graphics-create)" 0.7 2.5 || bad="$bad graphics-create"
[ "$(res graphics-use1)" = dropped ] && [ "$(res graphics-use2)" = dropped ] || bad="$bad graphics-uses"
[ "$(res plain-use)" = ran ] || bad="$bad plain"
grep -q 'TIMED OUT: .* ran 1\.' "$work/server.log" && bad="$bad cut-at-normal-limit"
grep -q 'stopped where it is for good' "$work/server.log" || bad="$bad no-cap-stop"
[ "$el" -lt 120 ] || bad="$bad slow-exit=${el}s"
grep -E 'late compile|stopped where|TIMED OUT' "$work/server.log" | sed 's/^/    | /' | cut -c1-260
step $([ -z "$bad" ] && echo 0 || echo 1) "never-ending compile: stand-in at the limit, uses left out, stopped at the cap, no hang ($el s)$bad"

# 3 off
rm -rf "$work/c"; bad=
echo "  step 3 (slow, late OFF = before)"
boot VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=5 VKBRIDGE_COMPILE_TIMEOUT_S=2 CC_LATE_USE_S=3
[ "$(res compute-create)" = failed ] || bad="$bad compute-create"
[ "$(grep -c 'late compile' "$work/server.log")" = 0 ] || bad="$bad late-lines"
step $([ -z "$bad" ] && echo 0 || echo 1) "switch off: unchanged (the cut compute pipeline fails as before)$bad"

# 4 exit while a late compile spins (no regression on the destroy path)
rm -rf "$work/c"; bad=
echo "  step 4 (spin, limit 1 s, cap 30 s, late on: the device destroyed while the compile is in the driver)"
mode=--late-exit boot VKBRIDGE_LATE_COMPILE=1 VKBRIDGE_TEST_CRASH_PIPELINE=spin VKBRIDGE_COMPILE_TIMEOUT_S=1 VKBRIDGE_LATE_COMPILE_CAP_S=30
[ "$(res exit-create)" = ok ] || bad="$bad exit-create"
# the watchdog's bound for an interrupted compile of a 1 s limit: 2 x limit + 2 s from its start (vkb_guard_device_settle)
within "$(secs exit-destroy)" 0 4.5 || bad="$bad destroy-took=$(secs exit-destroy)"
grep -E 'late compile|left alive|abandon' "$work/server.log" | sed 's/^/    | /' | cut -c1-260
step $([ -z "$bad" ] && echo 0 || echo 1) "device destroyed while a late compile spins: the destroy returns within the watchdog's own bound$bad"

# 5 why a create did not go the late way, and which of those ran past the limit
rm -rf "$work/c"; bad=
echo "  step 5 (no late worker, slow 5 s, limit 2 s: every create on the calling thread, the marked ones past the limit)"
boot VKBRIDGE_LATE_COMPILE=1 VKBRIDGE_TEST_LATE_WORKERS=0 VKBRIDGE_TEST_CRASH_PIPELINE=slow VKBRIDGE_TEST_SLOW_S=5 VKBRIDGE_COMPILE_TIMEOUT_S=2 CC_LATE_USE_S=9
sum=$(grep 'late compile, device .*compiled on the calling thread' "$work/server.log" | grep -v ' 0 compiled on the calling thread' | tail -1)
echo "    | ${sum:0:400}"
echo "$sum" | grep -q 'compiled on the calling thread (every worker busy 3)' || bad="$bad no-reason-split"
echo "$sum" | grep -Eq '2 of them ran past the limit there: every worker busy 2$' || bad="$bad no-past-limit-count"
[ "$(res plain-use)" = ran ] || bad="$bad plain"
step $([ -z "$bad" ] && echo 0 || echo 1) "late summary: why creates stayed on the calling thread, and which ran past the limit there$bad"

if [ $fails = 0 ]; then echo "OK: 5 steps"; else echo "FAILED: $fails of 5 steps"; exit 1; fi
