#!/bin/bash
# The per-call tracking gate (server/server_percall.c, VKBRIDGE_PERCALL_GATING): that it keeps what a reader needs, drops what none does,
# and that the emulation tests of the suite give the same answers with it on. A server of its own per step (its own socket and cache dir).
#   1  Mali imitation (mali_env's gaps, r49p1), gate on + strict: percall_check bc passes (the app's compute state survives a copy into a
#      BC image: first BC image made mid-recording, an existing one, dispatch-copy-dispatch); the log says compute state is kept "from now on
#      (first BC image)", after the device line that lists cmdstate-compute as a shadow with a reader;
#   2  the same with the gate off (VKBRIDGE_PERCALL_GATING=0, the default): passes, all kept from the start, no arming line;
#   3  the guard: VKBRIDGE_TEST_PERCALL_NOARM=1 (never armed) - strict: the server aborts at vkb_emu_restore_compute (the check fails);
#      not strict: the guard logs it and the check fails on the output, i.e. a missed reader would show in both ways;
#   4  a device without nullDescriptor (percall_check nonull): the gate keeps no set -> layout map ("no shape hints kept"); with the gate off it does;
#   5  robust2_check (nullDescriptor enabled, as DXVK does): the hints are kept, nulldesc_check passes under strict;
#   6  a null written by an app that did not enable nullDescriptor (percall_check nullwrite): still replaced by a stand-in (the check runs),
#      counted by the guard; strict: the server aborts there, so the guard works;
#   7  a clean GPU: nothing is kept per call ("on []"), smoke passes;
#   8  the emulation tests of the host suite (run_tests.sh, only these names, both server modes) with gate on + strict: BC transcode/decode/Zink,
#      texcap, nulldesc, divisor (and the G925 variants), polygon, dynrend, depth clamp, push descriptors, robust2, cmdstate (errata);
#      VKB_PERCALL_SUITE=0 skips this step.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-percall-$$.sock
log=$work/server.log
srv=
MALI="VKBRIDGE_FAKE_MISSING=bc,clip,cull,divisor,maint5,depthclip,push,robustness2,dualsrc,fillmode,multiviewport,maint6,desclimits,opaquefd,lazymem,dmabuflinear,planarext vk_require_etc2=true vk_require_astc=true VKBRIDGE_BC_TRANSCODE=1 VKBRIDGE_FAKE_DRIVER_VERSION=r49p1:csf"
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  : > "$log"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_FAKE_DRIVER_VERSION -u VKBRIDGE_ERRATA_PROBE -u VKBRIDGE_PERCALL_GATING -u VKBRIDGE_PERCALL_STRICT "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  disown $srv 2>/dev/null # its abort (a step below makes it) is not news
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API
HIDE=VK_KHR_maintenance5,VK_KHR_push_descriptor,VK_EXT_robustness2,VK_KHR_robustness2,VK_EXT_vertex_attribute_divisor,VK_KHR_vertex_attribute_divisor,VK_EXT_depth_clip_enable,VK_KHR_maintenance6
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
# run <program> [args]: $rc its status, $res its last line, $new the server log lines it made
run() {
  local l; l=$(wc -l < "$log")
  timeout 300 "$out/$@" >$work/run.log 2>&1
  rc=$?
  res=$(tail -1 $work/run.log)
  sleep 0.3
  new=$(tail -n +$((l+1)) "$log")
}
mali() { start $MALI "$@"; }
mrun() { VKBRIDGE_HIDE_EXTS=$HIDE VKBRIDGE_MAX_API=1.3 run "$@"; }
has() { echo "$new" | grep -q -- "$1"; }

# 1: the compute state survives BC copies, gate on + strict
mali VKBRIDGE_PERCALL_GATING=1 VKBRIDGE_PERCALL_STRICT=1
mrun percall_check bc
if grep -q "^SKIP" $work/run.log; then true
else [ $rc = 0 ] && has "per-call tracking: on \[cmdstate-records,cmdstate-compute" && has "compute state is kept from now on (first BC image)" &&
  [ "$(grep -c '^PASS' $work/run.log)" -ge 4 ]; fi
step $? "gate on + strict, Mali imitation: $res; $(grep -c '^PASS' $work/run.log) checks; $(echo "$new" | grep -o 'compute state is kept from now on (first BC image)' | head -1)"

# 2: the gate off: kept from the start
mali VKBRIDGE_PERCALL_GATING=0 VKBRIDGE_PERCALL_STRICT=1
mrun percall_check bc
[ $rc = 0 ] && has "VKBRIDGE_PERCALL_GATING off: all kept" && ! has "kept from now on"
step $? "gate off: $res; nothing armed later, all kept from the start"

mali
mrun percall_check bc
[ $rc = 0 ] && has "VKBRIDGE_PERCALL_GATING off: all kept" && ! has "kept from now on"
step $? "gate unset (the default): off, all kept: $res"

# 3: the guard notices a shadow that was not armed
mali VKBRIDGE_PERCALL_GATING=1 VKBRIDGE_PERCALL_STRICT=1 VKBRIDGE_TEST_PERCALL_NOARM=1
mrun percall_check bc
r1=$rc
has "cmdstate-compute read at vkb_emu_restore_compute while not kept"
g1=$?
mali VKBRIDGE_PERCALL_GATING=1 VKBRIDGE_TEST_PERCALL_NOARM=1
mrun percall_check bc
r2=$rc
has "cmdstate-compute read at vkb_emu_restore_compute on device"
g2=$?
if grep -q "^SKIP" $work/run.log; then step 0 "(skipped: no BC1 sampling)"
else [ $r1 != 0 ] && [ $g1 = 0 ] && [ $r2 != 0 ] && [ $g2 = 0 ]; step $? "never armed: strict aborts at the reader ($r1), not strict the check fails on the output ($r2), both logged"; fi

# 4: no nullDescriptor: no hints kept (gate on), kept with the gate off
mali VKBRIDGE_PERCALL_GATING=1 VKBRIDGE_PERCALL_STRICT=1
mrun percall_check nonull
[ $rc = 0 ] && has "nulldesc-hints\]" && has "no shape hints kept"
step $? "no nullDescriptor, gate on: $res; hints not kept"
mali VKBRIDGE_PERCALL_GATING=0
mrun percall_check nonull
[ $rc = 0 ] && ! has "no shape hints kept"
step $? "no nullDescriptor, gate off: $res; hints kept as before"

# 5: nullDescriptor enabled: hints kept; the null-descriptor check passes under strict
mali VKBRIDGE_PERCALL_GATING=1 VKBRIDGE_PERCALL_STRICT=1
mrun robust2_check
r1=$rc
has "per-call tracking: on \[[a-z,-]*nulldesc-hints"
g1=$?
mrun nulldesc_check
[ $r1 = 0 ] && [ $g1 = 0 ] && [ $rc = 0 ] && ! has "no shape hints kept"
step $? "nullDescriptor enabled: robust2_check ok, hints kept, nulldesc_check: $res"

# 6: a null written without nullDescriptor: a stand-in still goes in, the guard counts it, strict aborts
mali VKBRIDGE_PERCALL_GATING=1
mrun percall_check nullwrite
[ $rc = 0 ] && has "nulldesc-hints read at a null descriptor written"
step $? "null written without nullDescriptor: $res; counted by the guard"
mali VKBRIDGE_PERCALL_GATING=1 VKBRIDGE_PERCALL_STRICT=1
mrun percall_check nullwrite
[ $rc != 0 ] && has "nulldesc-hints read at a null descriptor written while not kept"
step $? "the same under strict: the server aborts at the guard (the check fails: rc $rc)"

# 7: a clean GPU keeps nothing per call
start VKBRIDGE_PERCALL_GATING=1 VKBRIDGE_PERCALL_STRICT=1
VKBRIDGE_HIDE_EXTS= run vkbridge-smoke
[ $rc = 0 ] && has "per-call tracking: on \[\]; no reader, not kept \[cmdstate-records"
step $? "clean GPU: nothing kept per call; smoke: $res"

# 8: the emulation tests of the suite with the gate on + strict
if [ "${VKB_PERCALL_SUITE:-1}" != 0 ]; then
  names="smoke_push bcn_transcode bcn_zink bcn_decode texcap nulldesc divisor divisor_g925 divisor_khr polygon dynrend depthclamp robust2 cmdstate"
  VKBRIDGE_PERCALL_GATING=1 VKBRIDGE_PERCALL_STRICT=1 VKB_ONLY="$names" timeout 3000 ./run_tests.sh >$work/suite.log 2>&1
  rc=$?
  sum=$(grep '^== [0-9]* passed' $work/suite.log | tail -1)
  [ $rc = 0 ]
  step $? "run_tests.sh $names (gate on + strict, a gated-off read aborts the server): $sum"
  [ $rc = 0 ] || grep -E '^ +FAIL' $work/suite.log | head -5
fi

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
