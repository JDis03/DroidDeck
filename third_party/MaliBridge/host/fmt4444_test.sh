#!/bin/bash
# fmt4444: A4R4G4B4 textures (D3D9's A4R4G4B4 / X4R4G4B4 through DXVK: VK_FORMAT_A4R4G4B4_UNORM_PACK16, core since Vulkan 1.3).
# The first game through the bridge with ~200 of them (Trails in the Sky the 3rd, Mali-G615 r44p1) drew its world black; no
# cause shown. The startup probe fmt4444 samples known bits as A4R4G4B4 and as B4G4R4A4 swizzled back; the erratum fmt4444
# holds such textures as B4G4R4A4 only where the first is wrong and the second right (server_errata_fmt4444.c).
# A driver that samples A4R4G4B4 black is imitated beneath every layer (VKBRIDGE_ERRATA_IMITATE=fmt4444: red, green and blue
# of A4R4G4B4 views read zero). fmt4444_check makes textures as DXVK's D3D9 does and reads them sampled (plain, X4R4G4B4's
# alpha-one view, an app swizzle), copied back, cleared and blitted.
# A server of its own per step (own socket and cache directory: a fresh probe profile; switches in <cache>/env):
#   1  as it is: the probe passes, the erratum off, every reading right, no fmt4444 line (every driver that samples it right)
#   2  the imitation, the fix forced off: textures black (sampled 0,0,0,119), copies right; the probe fails with the pattern
#   3  the imitation, nothing forced (safe and performance mode): the probe turns the fix on; every reading right, the
#      textures held as B4G4R4A4
#   4  the fix forced on, nothing beneath: every reading right (the remap is exact on a driver without the bug)
#   5  byte for byte: step 1's readings equal those with the fix forced off (nothing changes where the probe passes)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-fmt4444-$$.sock
log=$work/server.log
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
start() { # start [env...]: a server of its own on a fresh cache directory (a fresh probe profile)
  stop
  rm -f "$sock"
  rm -rf "${cache:?}"; mkdir -p "$cache"
  : > "$log"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_FAKE_DRIVER_VERSION -u VKBRIDGE_ERRATA_PROBE -u VKBRIDGE_PROBE_FAKE -u VKBRIDGE_FAKE_DRIVER \
      VKBRIDGE_PROBE_BUDGET_S=0 "$@" VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
trap 'exit 143' TERM INT HUP
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API
fails=0 steps=0
step() { [ -n "$DBG" ] && [ "$1" != 0 ] && grep -i "fmt4444\|errata: device" "$log" | cut -c1-250; steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { # run -- env lines: $res the check's RESULT line, $rc its status
  shift
  printf '%s\n' "$@" > "$cache/env"
  timeout 120 "$out/fmt4444_check" >$work/run.log 2>&1
  rc=$?
  sleep 0.2
  res=$(grep "^RESULT\|^FAIL\|^SKIP" $work/run.log | head -1)
}
field() { echo "$res" | sed -n "s/.* $1=\([^ ]*\).*/\1/p"; }
RIGHT="sampled=136,68,34,119 x4=136,68,34,255 swz=34,255,136,68 raw=F00F.0FF0.1234.7842 clear=7842/136,68,34,119"
right() { [ "$(echo "$res" | sed 's/^RESULT //; s/ blit=.*//')" = "$RIGHT" ] && { [ "$(field blit)" = F00F.0FF0.1234.7842 ] || [ "$(field blit)" = none ]; }; }
IMI=VKBRIDGE_ERRATA_IMITATE=fmt4444
held="fmt4444: image .* A4R4G4B4 held as B4G4R4A4"

# 1 as it is
start
run -- VKBRIDGE_MODE=safe
r1=$res
if echo "$res" | grep -q "^SKIP"; then echo "SKIP: $res"; exit 0; fi
[ $rc = 0 ] && right && grep -q "probe: fmt4444  *pass .*a4r4g4b4: 136,68,34,119 right, copied back 7842; b4g4r4a4_swizzle: 136,68,34,119 right" "$log" &&
  grep -q "errata: device .*: on [^;]*; off .*fmt4444" "$log" && ! grep -q "fmt4444:" "$log"
step $? "as it is: probe $(grep -o 'probe: fmt4444  *[a-z]*' "$log" | awk '{print $3}'), the erratum off, every reading right, no fmt4444 line ($res)"
# 2 the imitation, the fix forced off: black textures
start $IMI
run -- VKBRIDGE_ERRATA=-fmt4444
[ $rc = 2 ] && [ "$(field sampled)" = 0,0,0,119 ] && [ "$(field raw)" = F00F.0FF0.1234.7842 ] &&
  grep -q "probe: fmt4444  *fail .*A4R4G4B4 samples wrong, the same bits as B4G4R4A4 swizzled right" "$log" &&
  grep -q "errata: fmt4444 OFF (VKBRIDGE_ERRATA=-fmt4444; it would be on: probe fmt4444 failed" "$log" && ! grep -q "$held" "$log"
step $? "black A4R4G4B4 sampling imitated, fix forced off: sampled $(field sampled) (black), copies $(field raw) right; the probe fails with the pattern ($res)"
# 3 the imitation, nothing forced: the probe turns the fix on
for mode in safe performance; do
  start $IMI
  run -- VKBRIDGE_MODE=$mode
  [ $rc = 0 ] && right && grep -q "errata: fmt4444 ON (probe fmt4444 failed; $mode mode) - F-4444" "$log" && grep -q "$held" "$log" &&
    grep -q "errata: fmt4444: A4R4G4B4 textures held as B4G4R4A4" "$log"
  step $? "the imitation, the probe's failure turns the fix on ($mode mode): every reading right, $(grep -c "$held" "$log") texture line(s) ($res)"
done
# 4 forced on, nothing beneath
start
run -- VKBRIDGE_ERRATA=+fmt4444
[ $rc = 0 ] && right && grep -q "errata: fmt4444 ON (VKBRIDGE_ERRATA=+fmt4444[^)]*) - F-4444" "$log" && grep -q "$held" "$log"
step $? "forced on over a driver that samples it right: every reading right ($res)"
# 5 byte for byte where the probe passes
start
run -- VKBRIDGE_ERRATA=-fmt4444
[ -n "$r1" ] && [ "$r1" = "$res" ] && ! grep -q "fmt4444:" "$log"
step $? "byte for byte: step 1's readings equal the fix forced off ($res)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
