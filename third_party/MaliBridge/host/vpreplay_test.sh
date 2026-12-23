#!/bin/bash
# vpreplay (GitHub #72: a ViewportIndex written by the vertex shader lands in viewport 0): tests/vpindex_draw_check --more run
# THROUGH the bridge, a server of its own per step, lavapipe (it has multiViewport and shaderOutputViewportIndex). The check
# draws instance k into viewport k (static, dynamic, one draw per viewport, indexed, indirect, indexed indirect-count,
# vkCmdSetViewportWithCount, inside an occlusion query) and a draw inside a pipeline-statistics query (4 primitives, not 16).
#   1  the driver as it is (multiViewport native, the index honoured): 15/15 PASS, no vpreplay line at all;
#   2  P2, multiViewport emulated (VKBRIDGE_FAKE_MISSING=multiviewport, as the mali profile and Mali-G720 r44p1): 15/15 PASS, the
#      once-per-pipeline line '(P2 multiViewport emulated)' and the totals: 3 pipelines, 11 draws replayed, 12 variants, 1 left
#      (the statistics query's draw);
#   3  VKBRIDGE_EMU_VPREPLAY=0 on P2: the multi-viewport cases FAIL again (the switch; today's picture);
#   4  P1 imitated (VKBRIDGE_TEST_VPINDEX_ZERO=1: the driver stores 0 for every ViewportIndex, the G615's picture) with
#      VKBRIDGE_ERRATA=-vp_replay: the multi-viewport cases FAIL (the imitation bites);
#   5  P1 imitated with VKBRIDGE_ERRATA=+vp_replay: 15/15 PASS, '(P1 driver ignores it)';
#   6  P1 on the reported driver by its range (VKBRIDGE_FAKE_DRIVER_VERSION=r44p1@Mali-G615 MC6), imitated: vp_replay ON by the
#      range, 15/15 PASS, and MK-50's hide steps aside (tests/vpindex_check: shaderOutputViewportIndex=1);
#   7  P1 decided by the startup probe's pattern (VKBRIDGE_TEST_VPINDEX_IGNORED=1 imitates viewport_flip's two-viewport picture),
#      imitated: vp_replay ON (probe), 15/15 PASS.
#   0  the check itself, natively under Khronos synchronization validation (where the host has the layer): no SYNC-HAZARD. The
# G720 tablet run of f4f1a544 read every case one draw late (the copy to the readback buffer raced the render pass on Mali's
#      tiler: no dependency from the attachment write to the copy), which lavapipe and RADV never show in pixels.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-vpreplay-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
# run <name> [server env...]: $rc (vpindex_draw_check's exit), $res (its RESULT line), $feat (vpindex_check's line), $log
run() {
  local d=$work/$1; shift
  stop; rm -f "$sock"; mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE -u VKBRIDGE_FAKE_DRIVER_VERSION \
      -u VKBRIDGE_ERRATA_PROBE -u VKBRIDGE_PROBE_FAKE -u VKBRIDGE_TEST_VPINDEX_IGNORED -u VKBRIDGE_TEST_VPINDEX_ZERO -u VKBRIDGE_EMU_VPREPLAY \
      VKBRIDGE_PROBE_BUDGET_S=${BUDGET:-0} "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 600); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  timeout 120 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= \
      "$out/vpindex_draw_check" --more >"$d/check.log" 2>&1
  rc=$?
  res=$(echo $(grep -m1 "checks," "$d/check.log"))
  feat=$(timeout 120 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= \
         "$out/vpindex_check" 2>&1 | grep '^multiViewport')
  sleep 0.3
  stop
}
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
once() { grep -c "vpreplay: pipeline .* writes ViewportIndex with 4 viewports: replayed per viewport ($1" "$log"; }
# the totals of the check's device (the feature check's own device replays nothing)
totals() { grep -o "vpreplay: device [0-9]*: replayed pipelines [0-9]*, replayed draws [1-9][0-9]*, variants built [0-9]*[^;]*; draws left in viewport 0 [0-9]*" "$log" | tail -1; }
shown() { echo "$feat" | grep -q "shaderOutputViewportIndex=1"; }

vl=${VKB_VALIDATION_LAYER:-}
if [ -z "$vl" ]; then
  for f in /usr/lib/x86_64-linux-gnu/libVkLayer_khronos_validation.so /usr/lib/libVkLayer_khronos_validation.so \
           "$HOME/.local/share/Steam/ubuntu12_64/libVkLayer_khronos_validation.so" "$HOME/.local/share/Steam/steamrt64/libVkLayer_khronos_validation.so"; do
    [ -f "$f" ] && { vl=$f; break; }
  done
fi
if [ -n "$vl" ]; then
  mkdir -p "$work/vl"
  printf '{"file_format_version":"1.2.0","layer":{"name":"VK_LAYER_KHRONOS_validation","type":"GLOBAL","library_path":"%s","api_version":"1.3.250","implementation_version":"1","description":"Khronos validation"}}\n' "$vl" >"$work/vl/VkLayer_khronos_validation.json"
  VK_LAYER_PATH=$work/vl VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= timeout 180 "$out/vpindex_draw_check" --more >"$work/sync.log" 2>&1
  hz=$(grep -c "SYNC-HAZARD" "$work/sync.log")
  [ "$hz" = 0 ] && grep -q "0 failed" "$work/sync.log"
  step $? "the check under synchronization validation: $hz SYNC-HAZARD message(s)$([ "$hz" = 0 ] || echo " ($(grep -m1 -o 'vkCmd[A-Za-z]*():  Hazard [A-Z_]* for [a-zA-Z]*' "$work/sync.log"))")"
else
  step 0 "the check under synchronization validation: SKIP (no Khronos validation layer on this host)"
fi
run plain
[ $rc = 0 ] && ! grep -q "vpreplay:" "$log"
step $? "the driver as it is: $res; vpreplay lines $(grep -c 'vpreplay:' "$log")"
run p2 VKBRIDGE_FAKE_MISSING=multiviewport
t=$(totals)
[ $rc = 0 ] && [ "$(once 'P2 multiViewport emulated')" -ge 3 ] &&
  echo "$t" | grep -q "replayed pipelines 3, replayed draws 11, variants built 12.*left in viewport 0 1$"
step $? "P2, multiViewport emulated: $res; $t"
run p2off VKBRIDGE_FAKE_MISSING=multiviewport VKBRIDGE_EMU_VPREPLAY=0
[ $rc = 1 ] && ! grep -q "vpreplay: pipeline" "$log"
step $? "P2 with VKBRIDGE_EMU_VPREPLAY=0: the first viewport only again ($res)"
run p1alone VKBRIDGE_TEST_VPINDEX_ZERO=1 VKBRIDGE_ERRATA=-vp_replay
[ $rc = 1 ] && grep -q "VKBRIDGE_TEST_VPINDEX_ZERO" "$log"
step $? "P1 imitated, vp_replay off: the imitation draws every instance in viewport 0 ($res)"
run p1 VKBRIDGE_TEST_VPINDEX_ZERO=1 VKBRIDGE_ERRATA=+vp_replay
t=$(totals)
[ $rc = 0 ] && [ "$(once 'P1 driver ignores it')" -ge 3 ] && echo "$t" | grep -q "replayed pipelines 3, replayed draws 11, variants built 12"
step $? "P1 imitated, vp_replay forced on: $res; $t"
run g615 VKBRIDGE_TEST_VPINDEX_ZERO=1 VKBRIDGE_FAKE_DRIVER_VERSION="r44p1@Mali-G615 MC6"
[ $rc = 0 ] && grep -q "errata: vp_replay ON" "$log" && shown && grep -q "vs_vpindex: not hidden: vp_replay" "$log"
step $? "r44p1 Mali-G615 MC6 (the range), imitated: $res; $feat; $(grep -o 'errata: vp_replay ON ([^)]*)' "$log" | head -1)"
BUDGET=60 run probe VKBRIDGE_TEST_VPINDEX_ZERO=1 VKBRIDGE_TEST_VPINDEX_IGNORED=1
[ $rc = 0 ] && grep -q "errata: vp_replay ON" "$log" && shown
step $? "the probe's pattern, imitated: $res; $(grep -o 'errata: vp_replay ON ([^)]*)' "$log" | head -1)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
