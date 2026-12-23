#!/bin/bash
# The app's compute state across a BC upload the bridge converts (tests/bcstate_check.c, server_emu_cmdstate.c): the
# converter binds its own set 0 and push constants inside the app's command buffer and vkb_emu_restore_compute puts
# the app's back. DXVK 3.x binds and pushes only with vkCmdBindDescriptorSets2 / vkCmdPushConstants2 (maintenance6);
# on a driver that has them (Mali-G925 r54+, lavapipe) those calls went straight to the driver, untracked, so the
# restore replayed nothing and the app's next dispatch ran with the converter's set and push constants.
# A server of its own per run, converting BC (VKBRIDGE_FAKE_MISSING=bc), on lavapipe (native maintenance6):
#   1  1.0 binds, BC upload: every word right (the tracker's old path);
#   2  2-form binds, RGBA8 upload (nothing converted): every word right (the control);
#   3  2-form binds, BC upload: every word right, the "2-forms tracked" line logged (the fix);
#   4  the same with VKBRIDGE_CMDSTATE_2FORMS=0: words wrong (the switch puts back the old behaviour, so the test sees the bug).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bcstate-$$.sock
srv=
fails=0 steps=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
# run <name> [server env...] -- [bcstate_check args]: $res, $slog, $o
run() {
  local name=$1; shift
  local e=()
  while [ "$1" != -- ]; do e+=("$1"); shift; done
  shift
  stop
  rm -f "$sock"
  rm -rf "$work/c"; mkdir -p "$work/c"
  slog=$work/$name.server.log; o=$work/$name.out
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE -u VKBRIDGE_CMDSTATE_2FORMS -u VKBRIDGE_BC_BATCH \
      -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_FAKE_MISSING=bc "${e[@]}" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  timeout 300 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    VKBRIDGE_CLIENT_LOG="$work/$name.client.log" "$out/bcstate_check" "$@" >"$o" 2>&1
  res=$?
  sleep 0.3
  stop
}
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
r() { grep -o "^RESULT.*\|^SKIP.*\|^FAIL.*" "$o" | head -1; }
conv() { grep -c "BC uploads so far\|BC emulation" "$slog"; }
tracked() { grep -c "compute state: vkCmdBindDescriptorSets2 / vkCmdPushConstants2 tracked" "$slog"; }

run v1 -- v1
[ $res = 0 ] && [ "$(conv)" -ge 1 ]
step $? "1.0 binds, BC upload: $(r)"
run v2img -- v2 image
[ $res = 0 ] && ! grep -q "^SKIP" "$o"
step $? "2-form binds, RGBA8 upload (control): $(r)"
run v2 -- v2
[ $res = 0 ] && [ "$(conv)" -ge 1 ] && [ "$(tracked)" -ge 1 ]
step $? "2-form binds, BC upload: $(r); tracked line $(tracked)"
run v2off VKBRIDGE_CMDSTATE_2FORMS=0 -- v2
[ $res != 0 ] && grep -q "^RESULT" "$o" && grep -q "compute state: 2-forms not tracked (VKBRIDGE_CMDSTATE_2FORMS=0)" "$slog"
step $? "2-form binds, BC upload, VKBRIDGE_CMDSTATE_2FORMS=0 (the old behaviour): $(r)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
