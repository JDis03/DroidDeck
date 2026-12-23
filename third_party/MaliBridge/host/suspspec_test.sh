#!/bin/bash
# The suspend/resume rules at the driver (tests/suspcheck_layer.c, loaded into the server only, counts breaches lavapipe
# accepts silently), with tests/pvsusp_check (one submit of three command buffers: suspended / resumed+suspended /
# resumed; cb1 ENDS inside the suspended rendering, as vkd3d-proton's lists do on tilers):
#   1  mirror (cb1 resets and writes a timestamp and sets an event before its suspended part), lavapipe's own suspend/resume:
#      nothing recorded between the suspended part and its resume (the client's query and event mirrors leave their copies
#      out of a command buffer that ends suspended: client/query.c, client/syncmirror.c), the timestamp still reads
#      (WAIT) and the event SET (the server answers them), pixels right;
#   2  the same with VKBRIDGE_SUSPEND_GUARD=0 (guest): the mirrors' barrier/copy/fill come between them again (the old
#      behaviour, so the test sees the breach);
#   3  Arm identity (pv_suspend makes the parts whole passes), rodepth: no store into the read-only depth attachment
#      (storeOp NONE in the suspending parts, VKBRIDGE_PVSUSP_STORE_NONE), a barrier before each resumed part so no part
#      LOADs what the previous one wrote unordered (VKBRIDGE_PVSUSP_BARRIER), pixels right, both counted in the device line;
#   4  Arm identity, rodepth, VKBRIDGE_PVSUSP_STORE_NONE=0: stores into the read-only depth again (2 parts);
#   5  Arm identity, VKBRIDGE_PVSUSP_BARRIER=0: resumed parts LOAD unordered again (2 parts).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-suspspec-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
trap 'exit 143' TERM INT HUP
# run <name> <client env (comma-separated, or -)> <pvsusp_check args> -- [server env...]
run() {
  local name=$1 cenv=$2 args=$3; shift 3; shift
  local d=$work/$name
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log; chk=$d/suspcheck.txt; cl=$d/client.out
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_FAKE_DRIVER -u VKBRIDGE_PV_SUSPEND -u VKBRIDGE_PVSUSP_STORE_NONE -u VKBRIDGE_PVSUSP_BARRIER \
      -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE VKBRIDGE_PROBE_BUDGET_S=0 SUSPCHECK_OUT=$chk "$@" \
      VK_LAYER_PATH=$out/suspcheck VK_INSTANCE_LAYERS=VK_LAYER_VKB_suspcheck \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  local ce=()
  [ "$cenv" != - ] && IFS=, read -ra ce <<< "$cenv"
  timeout 60 env -u VKBRIDGE_SUSPEND_GUARD "${ce[@]}" VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= \
    "$out/pvsusp_check" $args >$cl 2>&1
  rc=$?
  sleep 0.3
  stop
}
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
v() { grep -o "$1=[0-9]*" "$chk" 2>/dev/null | cut -d= -f2; }
chk_line() { cat "$chk" 2>/dev/null || echo "no layer output"; }
px() { grep -m1 '^pixels' $cl; }
mir() { grep -m1 '^mirror' $cl; }

# 1
run mirror - mirror --
[ $rc = 0 ] && [ "$(v between)" = 0 ] && [ "$(v parts)" = 3 ]
step $? "mirror, lavapipe's suspend/resume: rc $rc, $(px), $(mir); layer: $(chk_line)"
# 2
run mirroroff VKBRIDGE_SUSPEND_GUARD=0 mirror --
[ $rc = 0 ] && [ "$(v between)" -ge 1 ]
step $? "mirror, VKBRIDGE_SUSPEND_GUARD=0 (the old behaviour): rc $rc, $(mir); layer: $(chk_line)"
# 3
run arm - rodepth -- VKBRIDGE_FAKE_DRIVER=arm
[ $rc = 0 ] && [ "$(v ro_store)" = 0 ] && [ "$(v unordered)" = 0 ] && [ "$(v whole)" = 3 ] &&
  grep -q "pv_suspend: device [0-9]* gone; 3 rendering part(s) begun as whole passes so far (this device: 3); read-only depth/stencil stored NONE in 2 part(s); 2 barrier(s) before resumed parts" "$log"
step $? "Arm identity, rodepth: rc $rc, $(px); layer: $(chk_line); $(grep -o 'read-only depth/stencil stored NONE in [0-9]* part(s); [0-9]* barrier(s) before resumed parts' "$log" | tail -1)"
# 4
run armstore - rodepth -- VKBRIDGE_FAKE_DRIVER=arm VKBRIDGE_PVSUSP_STORE_NONE=0
[ $rc = 0 ] && [ "$(v ro_store)" = 2 ] && [ "$(v unordered)" = 0 ]
step $? "Arm identity, rodepth, VKBRIDGE_PVSUSP_STORE_NONE=0: rc $rc; layer: $(chk_line)"
# 5
run armbar - - -- VKBRIDGE_FAKE_DRIVER=arm VKBRIDGE_PVSUSP_BARRIER=0
[ $rc = 0 ] && [ "$(v unordered)" = 2 ]
step $? "Arm identity, VKBRIDGE_PVSUSP_BARRIER=0: rc $rc; layer: $(chk_line)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
