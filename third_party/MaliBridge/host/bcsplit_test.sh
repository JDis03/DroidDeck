#!/bin/bash
# VKBRIDGE_BC_SPLIT_SUBMIT (server/server_qlock.c): a batch whose command buffers include one the bridge recorded its BC
# converter dispatches into, with more command buffers after it, reaches the driver as two submits on the same queue (part 1:
# the batch's waits + the command buffers up to the converter-carrying one; part 2: the rest + every signal; the fence on the
# call's last submit). tests/bcsplit_check.c: an upload command buffer A (BC1, converted by the server) and B (reads the
# converted image back) in one batch with a timeline signal and a fence, three frames (one batch; three batches; three with the
# upload's batch waiting on a semaphore), vkQueueSubmit2 and vkQueueSubmit. Each run on a server of its own on lavapipe with
# BC emulated (VKBRIDGE_FAKE_MISSING=bc):
#   1  switch off: the conversions ran (BC uploads line, dispatches > 0), no 'BC split submit' line at all
#   2  switch on: frames 0 and 1 went to the driver as 2 submits each (2 split lines), frame 2's batch (it waits on a semaphore)
#      was left whole and counted, the device-end total says 2; the fence signalled and the timeline reached its value every
#      frame; the read-back texels equal the switch-off run's
#   3-4 the same with vkQueueSubmit (VkTimelineSemaphoreSubmitInfo)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
srvicd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bcsplit-$$.sock
srv=
fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -rf "$work" "$sock"' EXIT
# run <name> [server env...] -- [bcsplit_check args]: $res, $slog, $o
run() {
  local name=$1; shift
  local e=()
  while [ "$1" != -- ]; do e+=("$1"); shift; done
  shift
  stop
  rm -f "$sock"; rm -rf "$work/c"; mkdir -p "$work/c"
  slog=$work/$name.server.log; o=$work/$name.out
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE -u VKBRIDGE_BC_SPLIT_SUBMIT -u VKBRIDGE_BC_TRANSCODE \
      -u VKBRIDGE_PROBE -u WAYLAND_DISPLAY -u DISPLAY \
      VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_FAKE_MISSING=bc "${e[@]}" \
      VK_DRIVER_FILES="$srvicd" VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  timeout 300 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    "$out/bcsplit_check" "$@" >"$o" 2>&1
  res=$?
  for _ in $(seq 200); do grep -q "BC uploads so far" "$slog" && break; sleep 0.05; done
  sleep 0.3
  stop
  [ -n "${VKB_KEEP:-}" ] && cp "$slog" "$VKB_KEEP/bcsplit-$name.server.log" 2>/dev/null && cp "$o" "$VKB_KEEP/bcsplit-$name.out" 2>/dev/null
}
step() {
  if [ "$1" = 0 ]; then echo "ok   $2"; else
    echo "FAIL $2"; fails=$((fails+1))
    sed 's/^/     out: /' "$o" | tail -6
    grep -h "BC split submit\|BC uploads so far\|ERROR\|lost" "$slog" | head -8 | cut -c1-260 | sed 's/^/     srv: /'
  fi
}
val() { grep -o "$1=[0-9a-z.]*" "$o" | head -1 | cut -d= -f2; }
disp() { grep -o "BC uploads so far: .*" "$slog" | tail -1 | grep -o "[0-9]* dispatches" | head -1 | grep -o "[0-9]*"; }
nsplit() { grep -c "BC split submit: .* went to the driver as 2 submits" "$slog"; }
total() { grep -o "BC split submit: [0-9]* submission(s) split so far (switch VKBRIDGE_BC_SPLIT_SUBMIT=1)" "$slog" | tail -1 | grep -o "submit: [0-9]*" | grep -o "[0-9]*"; }

for api in v2 v1; do
  args=(); [ $api = v1 ] && args=(v1)
  run off-$api -- "${args[@]}"
  h0=$(val texels)
  nd=$(disp)
  nz=$(val nonzero)
  [ $res = 0 ] && [ -n "$h0" ] && [ "${nz:-0}" -gt 20000 ] && [ "${nd:-0}" -gt 0 ] && ! grep -q "BC split submit" "$slog"
  step $? "$api switch off: texels $h0 (${nz:-no} of 49152 read-back bytes not 0), the server's BC conversions recorded ${nd:-no} dispatches, $(grep -c 'BC split submit' "$slog") 'BC split submit' line(s)"

  run on-$api VKBRIDGE_BC_SPLIT_SUBMIT=1 -- "${args[@]}"
  [ $res = 0 ] && [ "$(val texels)" = "$h0" ] && [ "$(val fence_ok)" = 3 ] && [ "$(val timeline)" = 6 ]
  step $? "$api switch on: the check passed (fences $(val fence_ok)/3, timeline $(val timeline)/6), texels $(val texels) (switch off $h0)"
  ns=$(nsplit); tt=$(total)
  nw=$(grep -o "BC split submit: left whole so far: [0-9]* batch(es) with the bridge's BC conversions that wait on semaphores, 0 with a pNext chain" "$slog" | tail -1 | grep -o "so far: [0-9]*" | grep -o "[0-9]*")
  [ "$ns" = 2 ] && [ "${nw:-}" = 1 ] && [ "${tt:-}" = 2 ]
  step $? "$api switch on: $ns call(s) went to the driver as 2 submits (want 2: frames 0, 1), ${nw:-no} waiting batch(es) left whole (want 1: frame 2), device-end total ${tt:-none} (want 2)"
done

if [ $fails = 0 ]; then echo "OK: a converter-carrying batch reaches the driver as two submits with the switch on, the same texels, fences and timelines"; exit 0
else echo "FAILED: $fails step(s)"; exit 1; fi
