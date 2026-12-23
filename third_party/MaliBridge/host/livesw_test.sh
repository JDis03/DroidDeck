#!/bin/bash
# Live switches (server/server_live.c): <cache dir>/live re-read while the server runs, so one launch can A/B arms with no
# restart. One server process, Arm identity (pv_suspend on), tests/suspcheck_layer.c in the server (it counts at the driver),
# tests/pvsusp_check run four times with the file changed between runs, the server never restarted:
#   1  VKBRIDGE_PVSUSP_BARRIER=0 in the file: the 2 resumed parts LOAD unordered (no barrier)
#   2  =1: none unordered (the barrier back, same server); a not-live key in the same file (VKBRIDGE_PV_SUSPEND=0) refused
#      with a line, the parts still whole passes
#   3  =0 again: 2 unordered again
#   4  the file removed: the key back to its other sources (default on): none unordered; "(unset)" said
#   5  each change logged once with a time stamp (4 lines: unset->0, 0->1, 1->0, 0->unset)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-livesw-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
trap 'exit 143' TERM INT HUP
mkdir -p "$work/c"
log=$work/server.log; chk=$work/suspcheck.txt
echo "VKBRIDGE_PVSUSP_BARRIER=0" > "$work/c/live"
env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_PV_SUSPEND -u VKBRIDGE_PVSUSP_STORE_NONE -u VKBRIDGE_PVSUSP_BARRIER -u VKBRIDGE_LIVE \
    -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_FAKE_DRIVER=arm SUSPCHECK_OUT=$chk \
    VK_LAYER_PATH=$out/suspcheck VK_INSTANCE_LAYERS=VK_LAYER_VKB_suspcheck \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
v() { grep -o "$1=[0-9]*" "$chk" 2>/dev/null | cut -d= -f2; }
# one pvsusp_check run on the same server (the layer counts per device: each run's own): $du unordered, $dw whole passes, $rc
check() {
  rm -f "$chk"
  timeout 60 env VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= "$out/pvsusp_check" >$work/cl.out 2>&1
  rc=$?
  sleep 0.2
  du=$(v unordered); dw=$(v whole); du=${du:-x}; dw=${dw:-x}
}
flip() { printf '%s\n' "$@" > "$work/c/live.new" && mv "$work/c/live.new" "$work/c/live"; sleep 0.6; }

check
[ $rc = 0 ] && [ $du = 2 ] && [ $dw = 3 ]
step $? "BARRIER=0 from the live file: rc $rc, unordered $du, whole $dw"
flip VKBRIDGE_PVSUSP_BARRIER=1 VKBRIDGE_PV_SUSPEND=0
check
[ $rc = 0 ] && [ $du = 0 ] && [ $dw = 3 ] && grep -q "live switch: VKBRIDGE_PV_SUSPEND is not live" "$log"
step $? "=1, same server: rc $rc, unordered $du, whole $dw; not-live key refused: $(grep -c 'VKBRIDGE_PV_SUSPEND is not live' "$log")"
flip VKBRIDGE_PVSUSP_BARRIER=0
check
[ $rc = 0 ] && [ $du = 2 ]
step $? "=0 again: rc $rc, unordered $du"
rm -f "$work/c/live"; sleep 0.6
check
[ $rc = 0 ] && [ $du = 0 ] && grep -q "live switch: VKBRIDGE_PVSUSP_BARRIER 0 -> (unset)" "$log"
step $? "file removed (back to the default, on): rc $rc, unordered $du"
n=$(grep -c "live switch: VKBRIDGE_PVSUSP_BARRIER .* -> .* at [0-9][0-9]:[0-9][0-9]:[0-9][0-9]\.[0-9][0-9][0-9]" "$log")
[ "$n" = 4 ]
step $? "each change logged once with a time: $n lines ($(grep -o 'live switch: VKBRIDGE_PVSUSP_BARRIER [^ ]* -> [^ ]*' "$log" | sed 's/live switch: VKBRIDGE_PVSUSP_BARRIER //' | tr '\n' ';'))"
stop
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
