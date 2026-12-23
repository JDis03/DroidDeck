#!/bin/bash
# unboundmem (VKBRIDGE_UNBOUNDMEM=bind|free|both, server_unboundmem.c): two containment guards for Mali's near-zero / stale-address
# write faults (Resident Evil Village: TRANSLATION_FAULT Write at VA 0x100 / 0x4280 / 0x20200 / 0x89000, device lost on a
# G615). LAVAPIPE ONLY: steps 2, 5 and 7 drive spec-invalid sequences (a view of an image with no memory, memory freed
# while the GPU still writes it); never a real GPU's driver.
# A server of its own (its own socket and cache directory; the switch goes in <cache dir>/env):
#   1  off, bound: the valid order (bind, then view): 64 of 64 texels right, nothing of unboundmem logged;
#   2  bind, viewfirst (the view made before the bind): the image is bound to the bridge's own memory at the view, the
#      app's later bind is skipped: 64 of 64 texels right, the named early-bind and skipped-bind lines, the end's line
#      "bind: images 1, buffers 0 (... KiB), app binds skipped 1, failed 0";
#   3  bind, bound: the valid order is untouched: 64 of 64 right, the device's line, the end's "images 0, buffers 0";
#   4  free, freelate (the buffer's memory freed while a long dispatch writes it): the free is held, then let go once the
#      queue's work submitted before it has finished: the named hold line, the end's "held N ..., released after the
#      queues' work M" (M >= 1, 0 by the age or MB cap or memory low); the program finishes (wait=0 again=0);
#   5  free, bound: 64 of 64 right (holding the frees changes nothing a valid program sees);
#   6  vkbridge-smoke with VKBRIDGE_UNBOUNDMEM=both: all pass;
#   7  both, viewfirst: as 2 (the two arms together).
# Prints one line per step and "OK: N steps" / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-unboundmem-$$.sock
log=$work/server.log
lvp=${VKB_LVP_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_UNBOUNDMEM -u VKBRIDGE_UNBOUNDMEM_HOLD_MB -u VKBRIDGE_UNBOUNDMEM_HOLD_MS -u VKBRIDGE_HANG_DETECT \
      VK_DRIVER_FILES=$lvp VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] && cp "$log" "${KEEP_DIR:-/tmp}/unboundmem-server.log" 2>/dev/null; rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API SteamAppId SteamGameId VKBRIDGE_PCACHE_KEY
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

# run <program> [args] -- <env lines for <cache dir>/env>
run() {
  local prog=("$1"); shift
  while [ "$1" != -- ]; do prog+=("$1"); shift; done; shift
  printf '%s\n' "$@" > "$cache/env"
  local l; l=$(wc -l < "$log" 2>/dev/null || echo 0)
  timeout 120 "${prog[@]}" >$work/run.log 2>&1
  rc=$?
  res=$(grep -E '^(RESULT|FREELATE)' $work/run.log | tail -1)
  last=$(tail -1 $work/run.log)
  for _ in $(seq 60); do grep -q "device [0-9]* destroyed" <(tail -n +$((l+1)) "$log") 2>/dev/null && break; sleep 0.05; done
  new=$(tail -n +$((l+1)) "$log")
}
endl() { echo "$new" | grep -o 'unboundmem at the end: .*' | tail -1; }
alive() { kill -0 $srv 2>/dev/null; }

start
# 1
run "$out/unboundmem_check" bound --
[ $rc = 0 ] && [ "${res%% first*}" = "RESULT good=64/64" ] && ! echo "$new" | grep -qE "unboundmem (on|bind|free|at the end)"
step $? "off, bound: $res; unboundmem lines: $(echo "$new" | grep -cE "unboundmem (on|bind|free|at the end)")"

# 2
alive || start
run "$out/unboundmem_check" viewfirst -- VKBRIDGE_UNBOUNDMEM=bind
[ $rc = 0 ] && [ "${res%% first*}" = "RESULT good=64/64" ] &&
  echo "$new" | grep -q "unboundmem on (VKBRIDGE_UNBOUNDMEM=bind)" &&
  echo "$new" | grep -q "unboundmem bind: image 0x[0-9a-f]* (8x8x1 format 98 usage 0x[0-9a-f]*) had no memory at the app's vkCreateImageView: bound to [0-9]* bytes of the bridge's own memory" &&
  echo "$new" | grep -q "unboundmem bind: the app's vkBindImageMemory of image 0x[0-9a-f]* to memory 0x[0-9a-f]* offset 0 skipped" &&
  endl | grep -q "bind: images 1, buffers 0 ([0-9]* KiB), app binds skipped 1, failed 0"
step $? "bind, viewfirst: rc $rc, $res; $(endl)"

# 3
alive || start
run "$out/unboundmem_check" bound -- VKBRIDGE_UNBOUNDMEM=bind
[ $rc = 0 ] && [ "${res%% first*}" = "RESULT good=64/64" ] && echo "$new" | grep -q "unboundmem on (VKBRIDGE_UNBOUNDMEM=bind)" &&
  endl | grep -q "bind: images 0, buffers 0 (0 KiB), app binds skipped 0, failed 0"
step $? "bind, bound: $res; $(endl)"

# 4
alive || start
run "$out/unboundmem_check" freelate -- VKBRIDGE_UNBOUNDMEM=free
[ $rc = 0 ] && [ "$res" = "FREELATE done wait=0 again=0" ] && echo "$new" | grep -q "unboundmem on (VKBRIDGE_UNBOUNDMEM=free)" &&
  echo "$new" | grep -q "unboundmem free: the app's vkFreeMemory of 0x[0-9a-f]* ([0-9]* bytes) held until the queue work submitted before it has finished" &&
  endl | grep -q "free: held [1-9][0-9]* ([0-9.]* MiB most), released after the queues' work [1-9][0-9]*, after the age cap 0, at the MB cap 0, memory low 0"
step $? "free, freelate: rc $rc, $res; $(endl)"

# 5
alive || start
run "$out/unboundmem_check" bound -- VKBRIDGE_UNBOUNDMEM=free
[ $rc = 0 ] && [ "${res%% first*}" = "RESULT good=64/64" ] && echo "$new" | grep -q "unboundmem on (VKBRIDGE_UNBOUNDMEM=free)"
step $? "free, bound: $res; $(endl)"

# 6
alive || start
run "$out/vkbridge-smoke" -- VKBRIDGE_UNBOUNDMEM=both
[ $rc = 0 ] && echo "$new" | grep -q "unboundmem on (VKBRIDGE_UNBOUNDMEM=both)"
step $? "vkbridge-smoke, both: $last; $(endl)"

# 7
alive || start
run "$out/unboundmem_check" viewfirst -- VKBRIDGE_UNBOUNDMEM=both
[ $rc = 0 ] && [ "${res%% first*}" = "RESULT good=64/64" ] && endl | grep -q "bind: images 1, buffers 0 ([0-9]* KiB), app binds skipped 1, failed 0"
step $? "both, viewfirst: rc $rc, $res; $(endl)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
