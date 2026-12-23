#!/bin/bash
# vs_vpindex (MK-50, issue #72: Mali-G615 MC6 r44p1 ignores a ViewportIndex written by the vertex shader; every primitive
# lands in viewport 0): server_errata_vpindex.c hides Vulkan 1.2's shaderOutputViewportIndex there, so apps take their
# path without it, and KEEPS multiViewport (DXVK requires it: hiding it would refuse every D3D11 device on that phone).
# tests/vpindex_check prints what the first GPU shows and makes a device with shaderOutputViewportIndex enabled anyway.
# A server of its own per step, lavapipe:
#   1  as it is: shaderOutputViewportIndex 1, multiViewport 1, no vs_vpindex line;
#   2  the reported driver (VKBRIDGE_FAKE_DRIVER_VERSION=r44p1@Mali-G615 MC6) with vp_replay off (VKBRIDGE_ERRATA=-vp_replay, MK-51:
#      by default the replay draws the index there and MK-50 steps aside, step 2b): shaderOutputViewportIndex 0, multiViewport and
#      maxViewports as the driver's, the device made with the feature taken off it (logged);
#   2b the same driver as it comes (vp_replay on): shown 1, "vs_vpindex: not hidden: vp_replay draws each viewport";
#   3  narrow: r44p1 on a Mali-G720 and r44p2 on the G615: shown 1;
#   4  by behaviour (the startup probe viewport_flip sees both instances of its two-viewport draw in viewport 0:
#      VKBRIDGE_TEST_VPINDEX_IGNORED=1 imitates that result on lavapipe): hidden on a driver outside the range (vp_replay off);
#   5  VKBRIDGE_ERRATA=-vs_vpindex on the reported driver: shown 1 (the switch);
#   6  the probe imitating the negative-height bug only (VKBRIDGE_PROBE_FAKE=viewport_flip:fail): not hidden (the pattern
#      is the index one, not any failure of the probe).
# 7 multiViewport EMULATED (the driver has none, VKBRIDGE_FAKE_MISSING=multiviewport; Galaxy Tab S10+ Mali-G720 r44p1
#      MC12: 'multiViewport NO, shaderOutputViewportIndex yes, maxViewports 1', issue #72): the emulation draws the first viewport
#      only, so shaderOutputViewportIndex is hidden (multiViewport still reported: DXVK requires it), logged, and taken off a device
#      made with it; VKBRIDGE_EMU_MULTIVIEWPORT=0 (no emulation) and VKBRIDGE_ERRATA=-vs_vpindex leave it shown.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-vpindex-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
# run <name> [server env...]: $got (vpindex_check's line), $log
run() {
  local d=$work/$1; shift
  stop; rm -f "$sock"; mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE -u VKBRIDGE_FAKE_DRIVER_VERSION \
      -u VKBRIDGE_ERRATA_PROBE -u VKBRIDGE_PROBE_FAKE -u VKBRIDGE_TEST_VPINDEX_IGNORED VKBRIDGE_PROBE_BUDGET_S=${BUDGET:-0} "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 600); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  got=$(timeout 120 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= \
        "$out/vpindex_check" 2>&1 | grep '^multiViewport')
  sleep 0.3
  stop
}
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
f() { echo "$got" | grep -o "$1=[-0-9]*" | head -1 | cut -d= -f2; }
shown() { [ "$(f shaderOutputViewportIndex)" = 1 ]; }
kept() { [ "$(f multiViewport)" = 1 ] && [ "$(f multiViewport1)" = 1 ] && [ "$(f maxViewports)" -ge 16 ] && [ "$(f device)" = 0 ]; }
line() { grep -c "errata: vs_vpindex" "$log"; }

run plain
shown && kept && [ "$(line)" = 0 ]
step $? "as it is: $got; vs_vpindex lines $(line)"
run g615 VKBRIDGE_FAKE_DRIVER_VERSION="r44p1@Mali-G615 MC6" VKBRIDGE_ERRATA=-vp_replay
! shown && kept && grep -q "errata: vs_vpindex: the app enabled shaderOutputViewportIndex anyway; taken off its device" "$log"
step $? "r44p1 Mali-G615 MC6, vp_replay off: $got; $(grep -o 'errata: vs_vpindex: [^(]*' "$log" | head -1)"
run g615r VKBRIDGE_FAKE_DRIVER_VERSION="r44p1@Mali-G615 MC6"
shown && kept && grep -q "errata: vs_vpindex: not hidden: vp_replay draws each viewport" "$log"
step $? "r44p1 Mali-G615 MC6 as it comes (vp_replay on): $got; $(grep -o 'errata: vs_vpindex: not hidden[^(]*' "$log" | head -1)"
run g720 VKBRIDGE_FAKE_DRIVER_VERSION="r44p1@Mali-G720 MC7"; a=$got; shown; ra=$?
run g615p2 VKBRIDGE_FAKE_DRIVER_VERSION="r44p2@Mali-G615 MC6"
[ $ra = 0 ] && shown
step $? "narrow: r44p1 G720 ($a), r44p2 G615 ($got)"
BUDGET=60 run probe VKBRIDGE_TEST_VPINDEX_IGNORED=1 VKBRIDGE_ERRATA=-vp_replay
! shown && kept && grep -q "viewport_flip.*the vertex shader's ViewportIndex ignored" "$log"
step $? "probe sees the pattern (imitated), no range: $got"
run off VKBRIDGE_FAKE_DRIVER_VERSION="r44p1@Mali-G615 MC6" VKBRIDGE_ERRATA=-vs_vpindex
shown && kept
step $? "VKBRIDGE_ERRATA=-vs_vpindex on the reported driver: $got"
BUDGET=60 run flip VKBRIDGE_PROBE_FAKE=viewport_flip:fail
shown && kept
step $? "the probe failing as the negative-height bug only: not hidden ($got)"
run emu VKBRIDGE_FAKE_MISSING=multiviewport
! shown && kept && grep -q "errata: vs_vpindex: shaderOutputViewportIndex hidden from clients.*multiViewport is emulated" "$log" \
  && grep -q "errata: vs_vpindex: the app enabled shaderOutputViewportIndex anyway; taken off its device" "$log"
step $? "multiViewport emulated (no driver multiViewport): $got; $(grep -o 'multiViewport is emulated[^)]*' "$log" | head -1)"
run emuoff VKBRIDGE_FAKE_MISSING=multiviewport VKBRIDGE_EMU_MULTIVIEWPORT=0
shown && [ "$(line)" = 0 ]
step $? "emulation off (VKBRIDGE_EMU_MULTIVIEWPORT=0): shown ($got)"
run emusw VKBRIDGE_FAKE_MISSING=multiviewport VKBRIDGE_ERRATA=-vs_vpindex
shown && kept
step $? "emulated, VKBRIDGE_ERRATA=-vs_vpindex: shown ($got)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
