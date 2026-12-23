#!/bin/bash
# Views named for every format (Trails through Daybreak's menu text on a G925, player logs: dots / none: kuro.exe's font
# path was not in any log; only BC views were named). Each distinct view combination a device makes - view format, the driver's
# view format, swizzle, view type - is named once on its device (the first 32), so the next upload names how a game's text
# texture is viewed. a8font_check makes DXVK's A8_UNORM font view (R8_UNORM with {ZERO,ZERO,ZERO,R}) and two plain R8 views.
#   1  Mali-gap profile (BC emulated): one 'image view: format 9 ... swizzle 0,0,0,r' line, one plain R8 line (the identity
#      spelled out is the same combination: not named twice), the check reads right
#   2  the same check twice in one server: still one line per combination per device (a new device names again: 2 each)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-viewnames-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> [env...]
  local d=$work/$1; shift; stop; rm -f "$sock"; mkdir -p "$d/c"; log=$d/vkbridge-server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE "$@" VKBRIDGE_PROBE=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
a8() { grep -c "image view: format 9 -> driver 9 (2D; swizzle 0,0,0,r)" "$log"; }
pl() { grep -c "image view: format 9 -> driver 9 (2D; swizzle identity)" "$log"; }
# 1
start s1 VKBRIDGE_FAKE_MISSING=bc
timeout 60 "$out/a8font_check" >"$work/c1.out" 2>&1; rc=$?; sleep 0.5
n=$(a8) p=$(pl)
[ $rc = 0 ] && [ "$n" = 1 ] && [ "$p" = 1 ]
step $? "1 A8 view lines $n (want 1), plain R8 lines $p (want 1), check rc $rc: $(tail -1 "$work/c1.out")"
# 2
timeout 60 "$out/a8font_check" >"$work/c2.out" 2>&1; rc=$?; sleep 0.5; stop
n=$(a8) p=$(pl)
[ $rc = 0 ] && [ "$n" = 2 ] && [ "$p" = 2 ]
step $? "2 a second process (a new device): A8 lines $n (want 2), plain $p (want 2)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
