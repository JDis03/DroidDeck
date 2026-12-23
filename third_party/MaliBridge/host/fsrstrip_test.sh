#!/bin/bash
# fsr_null_strip (server_fsrstrip.c): a VkRenderingFragmentShadingRateAttachmentInfoKHR with imageView NULL (vkd3d-proton chains one
# into every rendering on GPUs with attachmentFragmentShadingRate: G925, G720) must not reach Arm's driver (its slow path: 86 ms per
# attachment-less pass in a Lies of P run); one with a real view must. The test observer (VKBRIDGE_TEST_FSR_SEEN=1, nearest the
# driver) prints what reached it. noattach_check --vrs null|view makes the renderings (RADV, profile r56; lavapipe has no fragment
# shading rate). Steps:
#   1  Arm's identity, null views: 0 with no view reach the driver, the strip's line, fragments right;
#   2  Arm's identity, a real view: every one with its view reaches the driver (> 0), 0 with no view, fragments right;
#   3  VKBRIDGE_FSR_NULL_STRIP=0, null views: they reach the driver as before (> 0);
#   4  the desktop driver as it is (not Mali), null views: left alone by default (> 0 reach it);
#   5  VKBRIDGE_FSR_NULL_STRIP=1 on the desktop driver, null views: 0 reach it.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-fsrstrip-$$.sock
log=$work/server.log
srv=
. ./mali_profile.sh >/dev/null && mp_apply r56 >/dev/null || { echo "FAILED: mali profile r56"; exit 1; }
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"; : > "$log"
  env -u VKBRIDGE_NOATTACH_CLAMP -u VKBRIDGE_FSR_NULL_STRIP -u VKBRIDGE_FAKE_DRIVER -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE \
      VKBRIDGE_TEST_FSR_SEEN=1 "$@" VK_DRIVER_FILES=${VKB_RADV_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.1; done
}
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { # run <null|view>
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/noattach_check" --vrs "$1" >"$work/run.log" 2>&1
  rc=$?
}
seen() { # the observer's numbers for the check's device: "<no view> <with a view>" (none: "x x")
  local l; l=$(grep 'test: fsr observer, device' "$log" | grep -v ' 0 shading-rate struct(s) with no view and 0 with a view' | tail -1)
  [ -n "$l" ] || l=$(grep 'test: fsr observer, device' "$log" | tail -1)
  [ -n "$l" ] && echo "$l" | sed -E 's/.*: ([0-9]+) shading-rate struct\(s\) with no view and ([0-9]+) with a view.*/\1 \2/' || echo "x x"
}
frag_ok() { [ $rc = 0 ] && [ $(( $(grep -c '^PASS' "$work/run.log") + $(grep -c '^SKIP' "$work/run.log") )) = 17 ] && ! grep -q '^FAIL' "$work/run.log" && grep -q "VRS mode" "$work/run.log"; }
mkdir -p "$work/c"
# 1
start VKBRIDGE_FAKE_DRIVER=arm; run null; stop; read nv wv <<< "$(seen)"
grep -E 'fsr|fsr_null' "$log" | sed 's/^/    | /' | cut -c1-220
bad=; frag_ok || bad="$bad fragments(rc=$rc)"; [ "$nv" = 0 ] || bad="$bad no-view-reached=$nv"
grep -q 'fsr_null_strip: ' "$log" || bad="$bad no-strip-line"
step $([ -z "$bad" ] && echo 0 || echo 1) "1 Arm, null views: none reach the driver (no view $nv, with view $wv)$bad"
# 2
start VKBRIDGE_FAKE_DRIVER=arm; run view; stop; read nv wv <<< "$(seen)"
bad=; frag_ok || bad="$bad fragments(rc=$rc)"; [ "$nv" = 0 ] || bad="$bad no-view-reached=$nv"; [ "$wv" != x ] && [ "$wv" -gt 0 ] 2>/dev/null || bad="$bad real-views-missing=$wv"
step $([ -z "$bad" ] && echo 0 || echo 1) "2 Arm, a real view: it reaches the driver (no view $nv, with view $wv)$bad"
# 3
start VKBRIDGE_FAKE_DRIVER=arm VKBRIDGE_FSR_NULL_STRIP=0; run null; stop; read nv wv <<< "$(seen)"
bad=; frag_ok || bad="$bad fragments(rc=$rc)"; [ "$nv" != x ] && [ "$nv" -gt 0 ] 2>/dev/null || bad="$bad none-reached=$nv"
step $([ -z "$bad" ] && echo 0 || echo 1) "3 VKBRIDGE_FSR_NULL_STRIP=0: null views reach the driver as before (no view $nv)$bad"
# 4
start; run null; stop; read nv wv <<< "$(seen)"
bad=; frag_ok || bad="$bad fragments(rc=$rc)"; [ "$nv" != x ] && [ "$nv" -gt 0 ] 2>/dev/null || bad="$bad none-reached=$nv"
step $([ -z "$bad" ] && echo 0 || echo 1) "4 the desktop driver, default: left alone (no view $nv)$bad"
# 5
start VKBRIDGE_FSR_NULL_STRIP=1; run null; stop; read nv wv <<< "$(seen)"
bad=; frag_ok || bad="$bad fragments(rc=$rc)"; [ "$nv" = 0 ] || bad="$bad no-view-reached=$nv"
step $([ -z "$bad" ] && echo 0 || echo 1) "5 VKBRIDGE_FSR_NULL_STRIP=1 on the desktop driver: none reach it (no view $nv)$bad"
if [ $fails = 0 ]; then echo "OK: 5 steps"; else echo "FAILED: $fails of 5 steps"; exit 1; fi
