#!/bin/bash
# Family E (GitHub #78 Mega Man Star Force: the Arm r49 driver crashes inside vkCreateComputePipelines on two compute
# shaders every launch; the guard contains it, vkd3d-proton gets E_FAIL and the game closes): a compute create the guard
# made fail gets the empty compute stand-in under vkd3d-proton only (server_guard.c compute_standin). The server fakes the
# driver crash with VKBRIDGE_TEST_CRASH_PIPELINE=1 on marked pipelines (tests/crash_contain_check.c --familye). Steps:
#   1  engine vkd3d: both crashing pipelines come back VK_SUCCESS, their dispatches run and write nothing; one
#      'compute stand-in:' line each naming the stage hash and 'a contained driver crash'; the device NOT poisoned
#      (a normal compute pipeline after them computes right; 'device poisoned' never logged); the session report's
#      log table counts the stand-in line (info, 2);
#   2  engine DXVK: both fail as before (VK_ERROR_INITIALIZATION_FAILED, no stand-in line); not poisoned;
#   3  engine vkd3d with VKBRIDGE_COMPUTE_STANDIN=0: both fail as before (the switch is a real off).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-familye-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> [env...]
  local d=$work/$1; shift; stop; rm -f "$sock"; mkdir -p "$d/c"; sess=$d
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_COMPUTE_STANDIN VKBRIDGE_TEST_CRASH_PIPELINE=1 "$@" VKBRIDGE_PROBE=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$d/vkbridge-server.log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { CRASH_CHECK_ENGINE=$1 timeout 120 "$out/crash_contain_check" --familye >"$sess/client.out" 2>&1; rc=$?; sleep 1; stop; log="$sess/vkbridge-server.log"; }
lines() { grep -c "compute stand-in: compute stage h-[0-9a-f]* failed by the guard (a contained driver crash) on device" "$log" 2>/dev/null; }
# 1
start vkd3d; run vkd3d
n=$(lines)
[ $rc = 0 ] && [ "$n" -ge 1 ] && [ "$(grep -c 'compute stand-in:' "$log")" = 2 ] && grep -q "^PASS E1 vkd3d" "$sess/client.out" && grep -q "^PASS E2 not poisoned" "$sess/client.out" &&
  [ "$(grep -c 'CONTAINED driver crash' "$log")" -ge 1 ] && ! grep -q "device poisoned" "$log" &&
  grep -q "| info | [12] | .*compute stand-in: compute stage h-" "$sess/malibridge-report.md"
step $? "1 vkd3d: stand-in lines after a crash $n (>= 1; the 2nd create of the listed shader is not asked again), $(grep -c 'CONTAINED driver crash' "$log" 2>/dev/null) contained, client: $(grep -E '^(PASS|FAIL) E' "$sess/client.out" | cut -c1-90 | tr '\n' '|')"
# 2
start dxvk; run DXVK
n=$(lines)
[ $rc = 0 ] && [ "$n" = 0 ] && [ "$(grep -c '^PASS E1 other engine' "$sess/client.out")" = 2 ] && grep -q "^PASS E2 not poisoned" "$sess/client.out"
step $? "2 DXVK: unchanged (stand-in lines $n, want 0), client: $(grep -E '^(PASS|FAIL) E' "$sess/client.out" | cut -c1-70 | tr '\n' '|')"
# 3
start off VKBRIDGE_COMPUTE_STANDIN=0; run vkd3d
n=$(lines)
[ "$n" = 0 ] && grep -q "^FAIL E1 vkd3d" "$sess/client.out" && ! grep -q "compute stand-in" "$log"
step $? "3 vkd3d with VKBRIDGE_COMPUTE_STANDIN=0: fails as before (stand-in lines $n)"
# Family E step 2 (later-run try without optimisation): one cache dir across three server runs ('runs' of the game)
startk() { # startk <name> <cache dir> [env...]: like start, keeping the cache dir
  local d=$work/$1 c=$2; shift 2; stop; rm -f "$sock"; mkdir -p "$d" "$c"; sess=$d
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_COMPUTE_STANDIN "$@" VKBRIDGE_PROBE=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$d/vkbridge-server.log" --cache-dir "$c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
crashes() { grep -c 'CONTAINED driver crash' "$log" 2>/dev/null; }
# 4  =opt (faults only when optimised): run 1 stand-ins + listed x=2; run 2 built without optimisation (0 crashes, m=6 written);
#    run 3 built without optimisation at once (0 crashes, no try line)
c4=$work/c4
startk r1 $c4 VKBRIDGE_TEST_CRASH_PIPELINE=opt; run vkd3d; a1=$(crashes); s1=$(grep -c "compute stand-in:" "$log")
x1=$(grep -c " x=2" $c4/vkbridge-pipelines/stuck-pipelines.2 $c4/stuck-pipelines.2 2>/dev/null | awk -F: '{s+=$NF} END {print s+0}')
startk r2 $c4 VKBRIDGE_TEST_CRASH_PIPELINE=opt; CRASH_CHECK_EXPECT=built run vkd3d; a2=$(crashes)
t2=$(grep -c "asked of the driver again without optimisation" "$log"); b2=$(grep -c "built without optimisation, in" "$log")
startk r3 $c4 VKBRIDGE_TEST_CRASH_PIPELINE=opt; CRASH_CHECK_EXPECT=built run vkd3d; a3=$(crashes)
t3=$(grep -c "asked of the driver again" "$log"); o3=$(grep -c "are built without optimisation (logged once)" "$log")
[ "$a1" -ge 1 ] && [ "$s1" = 2 ] && [ "$x1" -ge 1 ] && [ "$a2" = 0 ] && [ "$t2" = 1 ] && [ "$b2" = 1 ] && grep -q "^PASS E1 built" "$sess/../r2/client.out" &&
  [ "$a3" = 0 ] && [ "$t3" = 0 ] && [ "$o3" = 1 ] && grep -q "^PASS E1 built" "$sess/client.out"
step $? "4 later-run noopt try (=opt): run1 crashes $a1 stand-ins $s1 x=2 lines $x1 | run2 crashes $a2 try $t2 built $b2 | run3 crashes $a3 try $t3 noopt-at-once $o3"
# 5  =1 (faults also without optimisation): run 2's try crashes once, both creates get the stand-in, the device is not poisoned
c5=$work/c5
startk q1 $c5 VKBRIDGE_TEST_CRASH_PIPELINE=1; run vkd3d
startk q2 $c5 VKBRIDGE_TEST_CRASH_PIPELINE=1; run vkd3d; a5=$(crashes); s5=$(grep -c "compute stand-in:" "$log")
[ "$a5" = 1 ] && [ "$s5" = 2 ] && ! grep -q "device poisoned" "$log" && grep -q "^PASS E2 not poisoned" "$sess/client.out"
step $? "5 the try crashes again (=1): run2 crashes $a5 (want 1), stand-ins $s5 (want 2), not poisoned"
# 6  a driver update: c5's shader keeps crashing the driver, also without optimisation: its tries end with try 3 (run 3, one crash),
#    then run 4 asks nothing (0 crashes, stand-ins). Lines carry the driver build (d-...). Another driver build
#    (VKBRIDGE_TEST_DKEY_SALT imitates it): run 5 asks once more (1 crash, the line says the driver changed), run 6 with that driver: 0;
#    a line from a build before this (no d-) is stamped with the driver it meets, not asked (run 7: 0 crashes, d- written)
startk q3 $c5 VKBRIDGE_TEST_CRASH_PIPELINE=1; run vkd3d; a6=$(crashes)
startk q3b $c5 VKBRIDGE_TEST_CRASH_PIPELINE=1; run vkd3d; a6b=$(crashes); s6=$(grep -c "compute stand-in:" "$log")
startk q4 $c5 VKBRIDGE_TEST_CRASH_PIPELINE=1 VKBRIDGE_TEST_DKEY_SALT=1; run vkd3d; a7=$(crashes); ch7=$(grep -c "the driver changed since it crashed on it" "$log")
startk q5 $c5 VKBRIDGE_TEST_CRASH_PIPELINE=1 VKBRIDGE_TEST_DKEY_SALT=1; run vkd3d; a8=$(crashes)
f5=$(find $c5 -name stuck-pipelines.2 | head -1); dl=$(grep -c " d-[0-9a-f]\{16\}" "$f5")
sed -i 's/ d-[0-9a-f]\{16\}//' "$f5"
startk q6 $c5 VKBRIDGE_TEST_CRASH_PIPELINE=1; run vkd3d; a9=$(crashes); dl9=$(grep -c " d-[0-9a-f]\{16\}" "$f5")
[ "$a6" = 1 ] && [ "$a6b" = 0 ] && [ "$s6" = 2 ] && [ "$a7" = 1 ] && [ "$ch7" -ge 1 ] && [ "$a8" = 0 ] && [ "$dl" -ge 1 ] && [ "$a9" = 0 ] && [ "$dl9" -ge 1 ] && ! grep -q "device poisoned" "$log"
step $? "6 driver update: try 3 crashes $a6 (want 1), then $a6b (want 0, stand-ins $s6) | new driver crashes $a7 (want 1), changed lines $ch7 | again $a8 | d- lines $dl | old line stamped: crashes $a9, d- lines $dl9"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
