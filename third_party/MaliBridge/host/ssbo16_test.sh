#!/bin/bash
# VKBRIDGE_SSBO_ALIGN (server_ssbo.c): minStorageBufferOffsetAlignment reported lower than the driver's (Mali: 64) so DXVK
# keeps raw and structured buffers as storage buffers, only where the startup probe ssbo_align (server_probe.c) saw the
# driver honour storage buffers bound at such offsets. On the desktop driver (lavapipe in the CI: its own value is 16; any of 16 or less),
# with a server of its own per step (socket, cache directory); VKBRIDGE_TEST_SSBO_DRIVER_ALIGN=64 makes the driver's value
# 64 as everything above it sees it (Mali's), VKBRIDGE_TEST_SSBO_ALIGN_IMITATE=<g> makes the probe's binds land at the
# offset rounded down to g (hardware that ignores the low bits). Steps (tests/ssbo16_check.c through the bridge):
#   1  the switch off: the driver's value, as the driver itself reports it; no "ssbo align" line; storage buffers bound at
#      16 read and write right (lavapipe allows 16)
#   2  off with the driver taken as 64: 64; nothing lowered
#   3  VKBRIDGE_SSBO_ALIGN=16: 16 in both queries, one line saying so with the driver's value; binds at 16 and 48 right
#      through a set write, a template, a push descriptor and a dynamic offset; the device's totals count them
#   4  =16 with the probe's binds imitated as rounded down to 64: the probe fails, 64 kept, the line says why
#   5  =16 with VKBRIDGE_PROBE_FAKE=ssbo_align:fail: 64 kept
#   6  =16 with the probe off (VKBRIDGE_PROBE=0): 64 kept ("not run")
#   7  =4: 4 (the probe's 4-byte case passed too)
#   8  =4 with the binds imitated as rounded down to 16: 16 (what the probe proved), not 4
#   9  a game's preset file (<cache dir>/presets/<appid>.env) only: that game gets 16, another game 64
#  10  =16 on a driver whose own value is 16 or less: nothing to lower, the probe skipped
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-ssbo16-$$.sock
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
srv=
log=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
start() { # start <cache name> [env...]: a server of its own, cache $work/<name>/c (kept across steps of one name), log $log
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c" "$d/s"
  log=$d/s/vkbridge-server.log
  : > "$log"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_PROBE_FAKE -u VKBRIDGE_PROBE -u VKBRIDGE_SSBO_ALIGN -u VKBRIDGE_TEST_SSBO_DRIVER_ALIGN -u VKBRIDGE_TEST_SSBO_ALIGN_IMITATE \
      VKBRIDGE_PROBE_BUDGET_S=60 "$@" VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 1200); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
run() { # run <offset> [env...]: ssbo16_check through the bridge; $got its output
  local o=$1
  shift
  got=$(env "$@" timeout 120 "$out/ssbo16_check" "$o" 2>&1)
}
lim() { echo "$got" | grep -m1 '^limit:'; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_FAKE_MISSING SteamAppId SteamGameId
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
ok() { echo "$got" | grep -q '^OK:'; }

native=$(VK_DRIVER_FILES=$icd timeout 60 "$out/ssbo16_check" 16 2>&1)
nat=$(echo "$native" | grep -m1 '^limit:')
natv=$(echo "$nat" | sed -n 's/^limit: p1=\([0-9]*\) p2=\1$/\1/p')
[ -n "$natv" ] && [ "$natv" -le 16 ] || { echo "OK: 0 steps (SKIP: the desktop driver's limit is above 16 or unreadable: $nat)"; exit 0; }
export VK_DRIVER_FILES=$out/vkbridge_icd.json
SEAM=VKBRIDGE_TEST_SSBO_DRIVER_ALIGN=64

start off
run 16
[ "$(lim)" = "$nat" ] && ok && ! grep -q "ssbo align" "$log"
step $? "1 off: the driver's value as it reports it ($(lim)), no ssbo align line, binds at 16 right ($(echo "$got" | grep '^data:'))"

start seam $SEAM
run 16
[ "$(lim)" = "limit: p1=64 p2=64" ] && ok && ! grep -q "reported (the driver's" "$log"
step $? "2 off, the driver taken as 64: $(lim), nothing lowered"

start seam $SEAM VKBRIDGE_SSBO_ALIGN=16
run 16
l3=$(lim); d16=$(echo "$got" | grep '^data:'); ok16=$(ok && echo y)
run 48
d48=$(echo "$got" | grep '^data:')
tot=$(grep -m1 "ssbo align: device [0-9]*: .*over its life" "$log")
n_of() { echo "$tot" | grep -o "$1 [0-9][0-9]*" | head -1 | grep -o '[0-9]*$'; }
[ "$l3" = "limit: p1=16 p2=16" ] && [ "$ok16" = y ] && ok &&
  grep -q "ssbo align: minStorageBufferOffsetAlignment 16 reported (the driver's 64; VKBRIDGE_SSBO_ALIGN=16" "$log" &&
  [ "$(n_of sets)" -ge 1 ] && [ "$(n_of templates)" -ge 1 ] && [ "$(n_of dynamic)" -ge 1 ] &&
  { echo "$d16" | grep -q "push skip" || [ "$(n_of pushes)" -ge 1 ]; }
step $? "3 =16: $l3; 16: $d16; 48: $d48; $(grep -m1 -o 'minStorageBufferOffsetAlignment 16 reported ([^)]*)' "$log"); totals: ${tot#*over its life: }"

start imi64 $SEAM VKBRIDGE_SSBO_ALIGN=16 VKBRIDGE_TEST_SSBO_ALIGN_IMITATE=64
run 16
[ "$(lim)" = "limit: p1=64 p2=64" ] && grep -q "ssbo align: VKBRIDGE_SSBO_ALIGN=16 asked, the driver's 64 kept: the ssbo_align probe did not pass (fail" "$log"
step $? "4 binds imitated as rounded down to 64: $(lim); $(grep -m1 -o 'the driver.s 64 kept: .*' "$log" | cut -c1-200)"

start fake $SEAM VKBRIDGE_SSBO_ALIGN=16 VKBRIDGE_PROBE_FAKE=ssbo_align:fail
run 16
[ "$(lim)" = "limit: p1=64 p2=64" ] && grep -q "the driver's 64 kept: the ssbo_align probe did not pass (fail" "$log"
step $? "5 VKBRIDGE_PROBE_FAKE=ssbo_align:fail: $(lim)"

start noprobe $SEAM VKBRIDGE_SSBO_ALIGN=16 VKBRIDGE_PROBE=0
run 16
[ "$(lim)" = "limit: p1=64 p2=64" ] && grep -q "the driver's 64 kept: the ssbo_align probe has not run" "$log"
step $? "6 the probe off: $(lim); $(grep -m1 -o 'the driver.s 64 kept: .*' "$log" | cut -c1-120)"

start seam $SEAM VKBRIDGE_SSBO_ALIGN=4
run 4
[ "$(lim)" = "limit: p1=4 p2=4" ] && ok && grep -q "minStorageBufferOffsetAlignment 4 reported (the driver's 64; VKBRIDGE_SSBO_ALIGN=4" "$log"
step $? "7 =4: $(lim); binds at 4: $(echo "$got" | grep '^data:')"

start imi16 $SEAM VKBRIDGE_SSBO_ALIGN=4 VKBRIDGE_TEST_SSBO_ALIGN_IMITATE=16
run 16
[ "$(lim)" = "limit: p1=16 p2=16" ] && grep -q "minStorageBufferOffsetAlignment 16 reported (the driver's 64; VKBRIDGE_SSBO_ALIGN=4" "$log"
step $? "8 =4, binds imitated as rounded down to 16: $(lim) ($(grep -m1 -o 'minStorageBufferOffsetAlignment [0-9]* reported ([^)]*)' "$log"))"

mkdir -p "$work/preset/c/presets"
echo "VKBRIDGE_SSBO_ALIGN=16" > "$work/preset/c/presets/4242.env"
start preset $SEAM
run 16 SteamAppId=4242
la=$(lim)
run 16 SteamAppId=4343
lb=$(lim)
[ "$la" = "limit: p1=16 p2=16" ] && [ "$lb" = "limit: p1=64 p2=64" ]
step $? "9 a preset file only: steam4242 $la, steam4343 $lb"

start plain VKBRIDGE_SSBO_ALIGN=16
run 16
[ "$(lim)" = "$nat" ] && ok && ! grep -q "reported (the driver's" "$log"
step $? "10 =16 on a driver of $natv: $(lim), nothing lowered"

stop
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
