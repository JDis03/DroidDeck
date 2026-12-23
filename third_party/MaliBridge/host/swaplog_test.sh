#!/bin/bash
# The swapchain lines in the client's log (client/wsi.c), at the default log level: one per swapchain at creation
# ("swapchain #N for <program>: WxH format F, images asked A given G, present mode asked M used U, frame queue limit Q,
# app frames in flight ?, <how presented>") and one at its destruction ("... ended: most images acquired at once K of G, P
# presents"). tests/swaplog_check makes a headless swapchain asking 3 images, acquires 2 before presenting either:
#   1  FIFO:    created line says asked 3 given 3, FIFO/FIFO, frame queue limit none; ended line says most 2 of 3, 3 presents
#   2  MAILBOX: the same with MAILBOX asked and used
#   3  VKBRIDGE_FRAME_QUEUE=2 with MAILBOX: headless images are not dma-bufs, so the limit does not apply: still none
# One line per step, "OK: ..." / "FAILED: ..." last. VKB_CLIENT_ICD=<icd json> tests another client build.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-sl.XXXX") # short: socket paths
sock=$work/s.sock
srv=
fails=0
trap '[ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
mkdir -p "$work/c"
env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE VKBRIDGE_PROBE_BUDGET_S=0 \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
[ -S "$sock" ] || { echo "FAILED: server did not start"; exit 1; }
run() { # run <name> <mode> [env...]: $res; the client log in $work/<name>.client.log
  local name=$1 mode=$2; shift 2
  : > "$work/$name.client.log"
  env -u VKBRIDGE_FRAME_QUEUE -u VKBRIDGE_LOG_LEVEL "$@" VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
    VKBRIDGE_CLIENT_LOG="$work/$name.client.log" timeout 60 "$out/swaplog_check" --mode "$mode" --images 3 >"$work/$name.out" 2>&1
  res=$?
}
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); tail -3 "$work/$3.out" | sed 's/^/       /'; grep -i swapchain "$work/$3.client.log" | sed 's/^/       client: /' | head -4; fi; }
cre() { grep -m1 -o 'swapchain #[0-9]* for [^ ]*: .*' "$work/$1.client.log" | grep -v ' ended: ' ; }
end() { grep -m1 -o 'swapchain #[0-9]* for [^ ]* ended: .*' "$work/$1.client.log"; }
chk() { # chk <name> <mode> <queue>
  local c e
  c=$(cre "$1"); e=$(end "$1")
  [ $res = 0 ] && [[ "$c" == *"images asked 3 given 3, present mode asked $2 used $2, frame queue limit $3, app frames in flight ?"* ]] \
    && [[ "$c" == *" for swaplog_check: 64x64 format "* ]] && [[ "$e" == *"most images acquired at once 2 of 3, 3 presents"* ]]
}
run f FIFO;    chk f FIFO none;       step $? "1 FIFO: $(cre f | cut -c1-150) / $(end f | sed 's/^[^:]*: //')" f
run m MAILBOX; chk m MAILBOX none;    step $? "2 MAILBOX: $(cre m | sed 's/.*present mode/present mode/') / $(end m | sed 's/^[^:]*: //')" m
run q MAILBOX VKBRIDGE_FRAME_QUEUE=2; chk q MAILBOX none; step $? "3 frame queue 2 on a headless swapchain: limit none" q
if [ $fails = 0 ]; then echo "OK: the swapchain lines say images asked/given, present mode, frame queue and the most acquired at once"
else echo "FAILED: $fails step(s)"; exit 1; fi
