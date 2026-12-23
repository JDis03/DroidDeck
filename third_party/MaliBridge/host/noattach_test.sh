#!/bin/bash
# Renderings with no attachments (vkd3d-proton's UAV-only draws begin them at the device's maximum: 16384 x 16384 x 256 on our
# Mali profile; Mali walks every tile of that area, W3 fights) reach the driver at the size the draws
# use (server_noattach.c, VKBRIDGE_NOATTACH_CLAMP), with the same fragments. noattach_check (cases in the check's header):
#   1  default on Arm's driver (VKBRIDGE_FAKE_DRIVER=arm, Mali's identity): every slot's fragment count right; the server's first-clamp line ('noattach: ... reached the driver as ...'),
#      at least one restart on a grown scissor, the Layer and static-scissor pipelines and the query sent at the app's own size
#      (the device's end line counts them: renderings clamped, restarts, kept whole by reason, largest app size);
#   2  VKBRIDGE_NOATTACH_CLAMP=0 on Arm's driver: the same counts, no clamp line (as before);
#   3  default on a driver that is not Mali (lavapipe as it is): the same counts, no clamp line (no change on other GPUs);
#   4  Huawei's Maleoon (VKBRIDGE_FAKE_DRIVER=maleoon) by default: no clamp line;
#   5  VKBRIDGE_NOATTACH_CLAMP=1 on lavapipe: clamped (the switch turns it on anywhere);
#   6  vkd3d-proton on a GPU with attachmentFragmentShadingRate (G925) puts a VkRenderingFragmentShadingRateAttachmentInfoKHR with
#      imageView NULL in every rendering's pNext (vkd3d 3b5dd10 command.c:23339-23351): still clamped, same fragments
# (a LoP log: 'pass 16384x16384 c0 ... 0 prims' x39 = test80's clamp never fired); RADV with profile r56 (lavapipe has
#      no fragment shading rate; r49, the common G52/G68 set, hides it), Arm's identity;
#   7  the same with a REAL shading-rate view (rate 1x1): sent as the app asked (no clamp line), same fragments.
#   8  (run 1) renderings whose contents are secondaries (VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT: DXVK, Overwatch on the
# G720 tablet lost 46-51 % of GPU time to 16384x16384 passes of these): begun at the union of the scissors the executed secondaries
#      set, grown at a later vkCmdExecuteCommands, a secondary with a Layer pipeline back at the app's size; same fragments.
#   9  VKBRIDGE_NOATTACH_SECONDARY=0 (Arm's driver): those left as asked again (the device A/B switch), the rest still clamped.
#  10  the same switch live: one server, <cache dir>/live =0 for a first run (left as asked), removed for a second (clamped).
#  11  no pass added (device round 1, 11-29: the 1x1-then-restart form added one to every rendering it gave back): the driver's
#      vkCmdBeginRendering count (tests/suspcheck_layer.c beneath the server) with the clamp on = with it off.
#   H  (cases) an occlusion query begun in the primary inside a secondary-contents rendering: clamped, count exact (RADV, step 6).
#   I  (cases) a secondary with only a rasterizer-discard pipeline (DXVK's Overwatch form, device round 2): clamped (steps 1, 6),
#      no fragment, occlusion 0, the draw ran (vertex shader invocations).
# Desktop driver, spec-valid calls only (lavapipe by default). Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-noattach-$$.sock
log=$work/server.log
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"; : > "$log"
  env -u VKBRIDGE_NOATTACH_CLAMP -u VKBRIDGE_NOATTACH_SECONDARY -u VKBRIDGE_LIVE -u VKBRIDGE_FAKE_DRIVER -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.1; done
}
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() {
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/noattach_check" ${VRSARG:-} >"$work/run.log" 2>&1
  rc=$?
  sed 's/^/    /' "$work/run.log" | grep -E 'GPU:|RESULT|FAIL|SKIP' | head -20
}
counts_ok() { [ $rc = 0 ] && [ $(( $(grep -c '^PASS' "$work/run.log") + $(grep -c '^SKIP' "$work/run.log") )) = 17 ] && ! grep -q '^FAIL' "$work/run.log"; }
# the driver's vkCmdBeginRendering count for a run (tests/suspcheck_layer.c in the server, beneath it: 'whole=N')
SC="VK_LAYER_PATH=$out/suspcheck VK_INSTANCE_LAYERS=VK_LAYER_VKB_suspcheck SUSPCHECK_OUT=$work/sc.txt"
begins() { grep -o 'whole=[0-9]*' "$work/sc.txt" 2>/dev/null | tail -1 | cut -d= -f2; }

# 1 default
mkdir -p "$work/c"; rm -f "$work/sc.txt"; start VKBRIDGE_FAKE_DRIVER=arm $SC; run; stop; begins_on=$(begins)
grep 'noattach' "$log" | sed 's/^/    | /' | cut -c1-300
bad=
counts_ok || bad="$bad counts(rc=$rc)"
grep -q 'noattach: an attachment-less rendering of [0-9]*x[0-9]*x[0-9]* reached the driver as [0-9]*x[0-9]*x1 ' "$log" || bad="$bad no-clamp-line"
end=$(grep 'noattach: device [0-9]*: ' "$log" | tail -1)
echo "$end" | grep -Eq ' [1-9][0-9]* rendering\(s\) clamped' || bad="$bad none-clamped"
echo "$end" | grep -Eq ' [1-9][0-9]* restart\(s\) on a grown scissor' || bad="$bad no-restart"
echo "$end" | grep -Eq 'Layer/viewport pipeline [1-9]' || bad="$bad layer-not-kept"
echo "$end" | grep -Eq 'static scissor [1-9]' || bad="$bad static-not-kept"
echo "$end" | grep -Eq 'query or xfb [1-9]' || bad="$bad query-not-kept"
step $([ -z "$bad" ] && echo 0 || echo 1) "default: fragments right; clamped at the draws' size, restart on a grown scissor, Layer/static-scissor/query kept whole$bad"
# 8 (same run) secondary contents (DXVK's form, Overwatch on the G720 tablet: 16384x16384 passes ~60 ms each, 46-51 % of GPU time):
# D sent at the union of its secondaries' scissors (232x132 at (100,100)), E and G grown at their second vkCmdExecuteCommands,
# F (a Layer-writing pipeline in its secondary) back at the app's size; fragments and the query over G right (counts_ok above)
bad=
grep -q 'noattach: an attachment-less rendering of [0-9]*x[0-9]*x[0-9]* with secondary contents reached the driver as 232x132x1 at (100,100)' "$log" ||
  bad="$bad no-secondary-clamp-line-232x132"
echo "$end" | grep -q 'secondary contents: 5 clamped, ' || bad="$bad secondary-clamped-not-5"
echo "$end" | grep -q 'Layer/viewport pipeline 2,' || bad="$bad F-not-as-asked"
echo "$end" | grep -Eq 'secondary contents [0-9]+\), ' && ! echo "$end" | grep -Eq 'secondary contents 0\), ' && bad="$bad left-for-secondary-flag"
step $([ -z "$bad" ] && echo 0 || echo 1) "8 secondary contents: clamped to the union of the secondaries' scissors, grown at an execute, Layer secondary kept whole$bad"

# 2 off
start VKBRIDGE_FAKE_DRIVER=arm VKBRIDGE_NOATTACH_CLAMP=0; run; stop
bad=
counts_ok || bad="$bad counts(rc=$rc)"
grep -q 'noattach: an attachment-less rendering' "$log" && bad="$bad clamp-line-with-switch-off"
step $([ -z "$bad" ] && echo 0 || echo 1) "VKBRIDGE_NOATTACH_CLAMP=0: same fragments, nothing clamped$bad"

# 3 not Mali, 4 Maleoon: off by default
for case in "3 lavapipe as it is" "4 Maleoon (VKBRIDGE_FAKE_DRIVER=maleoon)"; do
  if [ "${case%% *}" = 3 ]; then start; else start VKBRIDGE_FAKE_DRIVER=maleoon; fi
  run; stop
  bad=
  counts_ok || bad="$bad counts(rc=$rc)"
  grep -q 'noattach: an attachment-less rendering' "$log" && bad="$bad clamped-by-default"
  step $([ -z "$bad" ] && echo 0 || echo 1) "${case}: default off (not Mali), same fragments$bad"
done
# 5 forced on
start VKBRIDGE_NOATTACH_CLAMP=1; run; stop
bad=
counts_ok || bad="$bad counts(rc=$rc)"
grep -q 'noattach: an attachment-less rendering of [0-9]*x[0-9]*x[0-9]* reached the driver as [0-9]*x[0-9]*x1 ' "$log" || bad="$bad no-clamp-line"
step $([ -z "$bad" ] && echo 0 || echo 1) "5 VKBRIDGE_NOATTACH_CLAMP=1 on lavapipe: clamped$bad"

# 9 VKBRIDGE_NOATTACH_SECONDARY=0 on Arm's driver: secondary contents as before 11-29 (left as asked, counted for the flag), the rest clamped
rm -f "$work/sc.txt"; start VKBRIDGE_FAKE_DRIVER=arm VKBRIDGE_NOATTACH_SECONDARY=0 $SC; run; stop; begins_off=$(begins)
bad=
counts_ok || bad="$bad counts(rc=$rc)"
grep -q 'with secondary contents reached the driver' "$log" && bad="$bad secondary-clamped-with-switch-off"
grep -q 'noattach: an attachment-less rendering of [0-9]*x[0-9]*x[0-9]* reached the driver as' "$log" || bad="$bad primary-clamp-gone"
grep 'noattach: device [0-9]*: ' "$log" | tail -1 | grep -q 'secondary contents 6), ' || bad="$bad not-6-left-for-the-flag"
step $([ -z "$bad" ] && echo 0 || echo 1) "9 VKBRIDGE_NOATTACH_SECONDARY=0: secondary contents left as asked (6), the rest clamped, same fragments$bad"

# 11 no pass added: the driver gets exactly as many vkCmdBeginRendering with the secondary clamp on (step 1) as off (step 9): every
# secondary-contents rendering is begun once, clamped (D E G H) or as asked (F, a Layer pipeline); never 1x1 first then a restart
bad=
[ -n "$begins_on" ] && [ -n "$begins_off" ] || bad="$bad no-count(on='$begins_on',off='$begins_off')"
[ "$begins_on" = "$begins_off" ] || bad="$bad begins-on-$begins_on-off-$begins_off"
step $([ -z "$bad" ] && echo 0 || echo 1) "11 the clamp adds no pass: $begins_on driver begins on, $begins_off off (as-asked fallback costs nothing)$bad"

# 10 the same switch live (<cache dir>/live, one server, two runs): =0 in the file -> left as asked (4); the file removed -> clamped (3)
start VKBRIDGE_FAKE_DRIVER=arm
echo "VKBRIDGE_NOATTACH_SECONDARY=0" > "$work/c/live"; sleep 0.6
run; rc1=$rc; cp "$work/run.log" "$work/run1.log"
rm -f "$work/c/live"; sleep 0.6
run; stop
bad=
[ $rc1 = 0 ] && [ $rc = 0 ] || bad="$bad rc($rc1,$rc)"
ends=$(grep 'noattach: device [0-9]*: ' "$log")
echo "$ends" | sed -n 1p | grep -q 'secondary contents: 0 clamped, .*secondary contents 6), ' || bad="$bad run1-not-left"
echo "$ends" | sed -n 2p | grep -q 'secondary contents: 5 clamped, .*secondary contents 0), ' || bad="$bad run2-not-clamped"
grep -q 'live switch: VKBRIDGE_NOATTACH_SECONDARY' "$log" || bad="$bad no-live-switch-line"
step $([ -z "$bad" ] && echo 0 || echo 1) "10 VKBRIDGE_NOATTACH_SECONDARY live in <cache dir>/live: 0 -> left as asked, removed -> clamped, one server$bad"

# 6, 7: the shading-rate struct in pNext (RADV, spec-valid calls only; profile r56 shows VK_KHR_fragment_shading_rate)
. ./mali_profile.sh >/dev/null && mp_apply r56 >/dev/null || { echo "FAIL mali profile r56"; fails=$((fails+1)); }
VKB_HOST_ICD=/usr/share/vulkan/icd.d/radeon_icd.json
for mode in null view; do
  VRSARG="--vrs $mode"; start VKBRIDGE_FAKE_DRIVER=arm; run; stop; VRSARG=
  grep 'noattach' "$log" | sed 's/^/    | /' | cut -c1-200
  bad=
  counts_ok || bad="$bad counts(rc=$rc)"
  grep -q "VRS mode $mode" "$work/run.log" || bad="$bad no-vrs-mode-line"
  if [ $mode = null ]; then
    grep -q 'noattach: an attachment-less rendering of [0-9]*x[0-9]*x[0-9]* reached the driver as [0-9]*x[0-9]*x1 ' "$log" || bad="$bad no-clamp-line"
    # RADV has inheritedQueries: H's occlusion query begun in the primary inside the rendering, clamped and its count exact (counts_ok)
    grep 'noattach: device [0-9]*: ' "$log" | tail -1 | grep -q 'secondary contents: 5 clamped, ' || bad="$bad H-or-I-not-clamped"
    step $([ -z "$bad" ] && echo 0 || echo 1) "6 shading-rate struct with a NULL view in pNext (vkd3d on G925): clamped, same fragments$bad"
  else
    # (the secondary-contents renderings D-G carry no shading-rate struct: clamped as in run 1, their own line)
    grep -q 'noattach: an attachment-less rendering of [0-9]*x[0-9]*x[0-9]* reached' "$log" && bad="$bad clamped-with-a-real-shading-rate-view"
    step $([ -z "$bad" ] && echo 0 || echo 1) "7 a real shading-rate view: sent as asked, same fragments$bad"
  fi
done

if [ $fails = 0 ]; then echo "OK: 11 steps"; else echo "FAILED: $fails of 11 steps"; exit 1; fi
