#!/bin/bash
# The per-swapchain 'frame timing:' line (client/wsi.c, client/wsi_wayland.c) at the client's DEFAULT log level (no
# VKBRIDGE_LOG_LEVEL: what reaches a player's game log), so an upload shows what holds a game's frame rate: how often the
# app presented, how long its thread waited in our acquires and present waits, how often the compositor showed a frame
# and its refresh (wp_presentation, a sample of 64 frames), and the pacer's state. A fake gamescope
# (tests/fake_nested_wayland.py --presentation) takes the frames; one server per step:
#   1  the app's own 30 fps (33 ms of CPU a frame) on a 16.67 ms FIFO: app ~33 ms, acquires wait < 3 ms a frame,
#      shown ~33 ms on a refresh of 16.67 ms, pacer off;
#   2  a light app (2 ms) on a 33.3 ms FIFO: app ~33 ms, acquires wait >= 20 ms a frame (the compositor holds it),
#      refresh 33.33 ms;
#   3  a compositor without wp_presentation: the line says it gave no presentation times;
#   4  a swapchain of 100 frames (under the first line's 600): one line at its end;
#   5  a DXVK-shaped GPU-bound game with VKBRIDGE_PACER=1 (tests/pacer_check): the line says the pacer is on and engaged;
#      6 the same with the pacer off: 'pacer off'.
# Skipped without python3. One line per step, "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkb-ft.XXXX") # short: socket paths
sock=$work/s.sock
srv=
fake=
fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
stop_fake() { [ -n "$fake" ] && kill $fake 2>/dev/null && wait $fake 2>/dev/null; fake=; }
trap 'stop; stop_fake; [ -n "${VKB_KEEP:-}" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name>: a server of its own
  stop
  rm -f "$sock"
  mkdir -p "$work/c"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_FRAME_QUEUE -u VKBRIDGE_LATLOG -u VKBRIDGE_HITCH_MS -u VKBRIDGE_PRESENT_WAIT -u VKBRIDGE_PACER \
      VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_TEST_SCANOUT=memfd $tlenv \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$1.server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
fake_start() { # fake_start [fake args...]
  stop_fake
  rm -f "$work/nested.sock" "$work/host.sock" "$work/fake.out"
  python3 -I ../tests/fake_nested_wayland.py --nested "$work/nested.sock" --host "$work/host.sock" --log "$work/fake.jsonl" "$@" \
    > "$work/fake.out" 2>&1 &
  fake=$!
  for _ in $(seq 400); do grep -q ready "$work/fake.out" 2>/dev/null && break; kill -0 $fake 2>/dev/null || break; sleep 0.05; done
}
run() { # run <name> <program> [env...] -- <args>: $res, the client log at the default level
  local name=$1 prog=$2; shift 2
  local e=()
  while [ "$1" != -- ]; do e+=("$1"); shift; done
  shift
  clog=$work/$name.client.log
  : > "$clog"
  start "$name"
  timeout 120 env -u VKBRIDGE_WSI_AHB -u VKBRIDGE_WSI_SHM -u VKBRIDGE_PRESENT_WAIT -u VKBRIDGE_PACER -u VKBRIDGE_FRAME_QUEUE \
    -u VKBRIDGE_LATLOG -u VKBRIDGE_LOG_LEVEL -u VKBRIDGE_DEBUG -u VKBRIDGE_PRESENT_RELEASE_THREAD -u VKBRIDGE_ASYNC_ACQUIRE -u DISPLAY \
    "${e[@]}" WAYLAND_DISPLAY="$work/nested.sock" VKBRIDGE_HOST_WAYLAND="$work/host.sock" VKBRIDGE_SOCKET="$sock" \
    VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= VKBRIDGE_CLIENT_LOG="$clog" \
    "$out/$prog" "$@" >"$work/$name.out" 2>&1
  res=$?
  sleep 0.2
}
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
ftl() { grep -m1 -o 'frame timing: .*' "$work/$1.client.log" || echo "no 'frame timing' line"; }
ftn() { grep -c 'frame timing: ' "$work/$1.client.log"; }
# num <name> <regex with one number group>: that number from the first frame timing line
num() { grep -m1 'frame timing: ' "$work/$1.client.log" | sed -nE "s/.*$2.*/\1/p" | head -1; }
within() { awk -v x="$1" -v a="$2" -v b="$3" 'BEGIN { exit !(x != "" && x + 0 >= a + 0 && x + 0 <= b + 0) }'; }
show() { sed 's/^/     /' "$work/$1.out" | tail -4; grep -iE 'timing|error|warn' "$work/$1.client.log" | head -8 | sed 's/^/     client: /'; }

if ! command -v python3 >/dev/null; then echo "SKIPPED: no python3"; exit 0; fi
tlenv=

APP='app presents every ([0-9.]+) ms'
ACQ='waited ([0-9.]+) ms in acquires'
SHOWN='shown every ([0-9.]+) ms'
REF='refresh of ([0-9.]+) ms'

# 1 the app's own 30 fps on a 16.67 ms FIFO
fake_start --vblank-ms 16.667 --presentation
run cap30 present_path_check -- lat --frames 700 --cpu-ms 33
a=$(num cap30 "$APP"); q=$(num cap30 "$ACQ"); sh=$(num cap30 "$SHOWN"); rf=$(num cap30 "$REF")
[ $res = 0 ] && within "$a" 31 37 && within "$q" 0 3 && within "$sh" 30 38 && within "$rf" 16.5 16.8 && \
  grep -m1 'frame timing: ' "$work/cap30.client.log" | grep -q 'pacer off'
s=$?; step $s "1 app's own 30 fps on a 16.67 ms FIFO: $(ftl cap30)"; [ $s = 0 ] || show cap30

# 2 a light app held by a 33.3 ms FIFO
fake_start --vblank-ms 33.333 --presentation
run fifo30 present_path_check -- lat --frames 700 --cpu-ms 2
a=$(num fifo30 "$APP"); q=$(num fifo30 "$ACQ"); rf=$(num fifo30 "$REF")
[ $res = 0 ] && within "$a" 31 37 && within "$q" 20 40 && within "$rf" 33.2 33.5
s=$?; step $s "2 light app on a 33.3 ms FIFO (the compositor holds it): $(ftl fifo30)"; [ $s = 0 ] || show fifo30

# 3 no wp_presentation
fake_start --vblank-ms 16.667
run nopres present_path_check -- lat --frames 700 --cpu-ms 2
[ $res = 0 ] && grep -m1 'frame timing: ' "$work/nopres.client.log" | grep -q 'the compositor gave no presentation times'
s=$?; step $s "3 compositor without wp_presentation: $(ftl nopres)"; [ $s = 0 ] || show nopres

# 4 a short swapchain: its line at the end
fake_start --vblank-ms 16.667 --presentation
run short present_path_check -- lat --frames 100 --cpu-ms 2
[ $res = 0 ] && [ "$(ftn short)" = 1 ] && grep -m1 'frame timing: ' "$work/short.client.log" | grep -q 'at its end.*shown: not sampled'
s=$?; step $s "4 a 100-frame swapchain: one line at its end: $(ftl short)"; [ $s = 0 ] || show short

# 5 + 6 the pacer's state (DXVK-shaped, GPU-bound)
GB="--gpu-ms 12 --cpu-ms 1 --frames 700 --measure 250"
fake_start --presentation
run gb_on pacer_check VKBRIDGE_PACER=1 -- $GB
if [ $res = 3 ]; then echo "SKIPPED 5-6: $(grep -m1 SKIPPED "$work/gb_on.out")"
else
  [ $res = 0 ] && grep 'frame timing: ' "$work/gb_on.client.log" | grep -qE 'pacer on, engaged for [1-9][0-9]*%'
  s=$?; step $s "5 GPU-bound DXVK-shaped, VKBRIDGE_PACER=1: $(ftl gb_on)"; [ $s = 0 ] || show gb_on
  fake_start --presentation
  run gb_off pacer_check -- $GB
  [ $res = 0 ] && grep -m1 'frame timing: ' "$work/gb_off.client.log" | grep -q 'pacer off'
  s=$?; step $s "6 the same, pacer off: $(ftl gb_off)"; [ $s = 0 ] || show gb_off
fi

if [ $fails = 0 ]; then echo "OK: the frame timing line tells the app's own limit from the compositor's at the default log level"
else echo "FAILED: $fails step(s)"; exit 1; fi
