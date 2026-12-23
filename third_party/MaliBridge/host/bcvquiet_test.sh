#!/bin/bash
# bc_variants quiet wait (11-21, a Galaxy A17 G57: the variants check ran past its limit during Steam's first start on a driver
# whose transcoder builds are slow). With a slow transcoder build (VKBRIDGE_PROBE_TX_FAKE) and the probes in the background
# (start budget 1 s), bc_variants waits until no client connected or compiled for VKBRIDGE_PROBE_QUIET_S:
#   1 fast builds: no wait, bc_variants runs as before
#   2 slow, no client within VKBRIDGE_PROBE_QUIET_FIRST_S (2): waits, then 'quiet after', then checks
#   3 slow, a client connects during the wait, VKBRIDGE_PROBE_QUIET_MAX_S 4: 'not run, not counted' (no bc_variants verdict)
#   4 slow, VKBRIDGE_PROBE_QUIET=0: no wait (the old behaviour)
#   7 slow, VKBRIDGE_PROBE_QUIET unset: no wait (t87: the wait ships off; steps 2, 3, 5, 6 set =1)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}; work=$(mktemp -d); sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bcvquiet-$$.sock; srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -rf "$work" "$sock"' EXIT
start() { local name=$1; shift; stop; rm -f "$sock"; mkdir -p "$work/c-$name"; slog=$work/$name.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_PROBE -u VKBRIDGE_PROBE_TX_FAKE -u VKBRIDGE_PROBE_QUIET -u VKBRIDGE_PROBE_QUIET_S \
      -u VKBRIDGE_PROBE_QUIET_MAX_S -u VKBRIDGE_PROBE_QUIET_FIRST_S -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_PROBE_BUDGET_S=1 \
      VKBRIDGE_TEST_BC_GPU=Mali-G925-Immortalis VKBRIDGE_FAKE_MISSING=bc "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c-$name" >/dev/null 2>&1 & srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done; }
waitfor() { for _ in $(seq $(( $2 * 10 ))); do grep -q "$1" "$slog" && return 0; sleep 0.1; done; return 1; }
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); grep -h "probe: bc_\|quiet" "$slog" | tail -4 | cut -c1-200 | sed 's/^/     /'; fi; }
SLOW="VKBRIDGE_PROBE_TX_FAKE=BC7->ASTC:4500"
ON="VKBRIDGE_PROBE_QUIET=1" # t87: the wait ships off; steps 2, 3, 5, 6 ask for it
start fast; waitfor "probe: bc_variants  " 120
step $(grep -q "probe: bc_variants  .*pass" "$slog" && ! grep -q "waits for a quiet device" "$slog"; echo $?) "1 fast builds: no wait, $(grep -o 'probe: bc_variants  .*' "$slog" | cut -c1-60)"
start slow "$SLOW" $ON VKBRIDGE_PROBE_QUIET_FIRST_S=2; waitfor "probe: bc_variants  " 120
step $(grep -q "bc_transcoders .*(slow" "$slog" && grep -q "waits for a quiet device" "$slog" && grep -q "the device is quiet after" "$slog" && grep -q "probe: bc_variants  .*pass" "$slog"; echo $?) "2 slow, no client: waited, then checked"
start busy "$SLOW" $ON VKBRIDGE_PROBE_QUIET_S=60 VKBRIDGE_PROBE_QUIET_MAX_S=4
waitfor "waits for a quiet device" 120 && VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 30 "$out/pipebound_check" >/dev/null 2>&1
waitfor "not run, not counted" 20
step $(grep -q "client process .* connected" "$slog" && grep -q "bc_variants: clients still connected or compiled .* not run, not counted" "$slog" && ! grep -q "probe: bc_variants  " "$slog"; echo $?) "3 slow, a client during the wait: not run, not counted"
# 5 the foreground with no start budget (VKBRIDGE_PROBE_BUDGET_S=0, as probe_tx_test runs): the start is never held by the wait
t0=$(date +%s%N); start fg "$SLOW" $ON VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_PROBE_QUIET_FIRST_S=60; t1=$(date +%s%N)
step $([ -S "$sock" ] && [ $(( (t1 - t0) / 1000000 )) -lt 30000 ] && grep -q "bc_transcoders .*(slow" "$slog"; echo $?) "5 foreground, no budget: socket up in $(( (t1 - t0) / 1000000 )) ms (not held by the wait)"
start off "$SLOW" VKBRIDGE_PROBE_QUIET=0; waitfor "probe: bc_variants  " 120
step $(grep -q "probe: bc_variants  " "$slog" && ! grep -q "waits for a quiet device" "$slog"; echo $?) "4 slow, VKBRIDGE_PROBE_QUIET=0: no wait"
# 6 the session killed during the wait (the app ends a session with SIGKILL): the wait is not a probe, so the next start must not judge
#   bc_variants as having died inside it, and runs it
start killed "$SLOW" $ON VKBRIDGE_PROBE_QUIET_S=60 VKBRIDGE_PROBE_QUIET_FIRST_S=60; waitfor "waits for a quiet device" 120; sleep 0.5
kill -9 $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
marked=$(grep -l '"running": "bc_variants"' "$work"/c-killed/probe-*.json 2>/dev/null | wc -l); beat=$(ls "$work"/c-killed/probe-*.json.beat 2>/dev/null | wc -l)
cp "$slog" "$work/killed-first.log"; start killed "$SLOW" $ON VKBRIDGE_PROBE_QUIET_FIRST_S=1; waitfor "probe: bc_variants  " 120
step $([ "$marked" = 0 ] && ! grep -Eq 'bc_variants.*(died|ended inside|without a word|1 of 3)' "$slog" && grep -q "probe: bc_variants  .*pass" "$slog"; echo $?) "6 killed during the wait: not marked as running ($marked), not judged, checked at the next start ($(grep -m1 -o 'probe: bc_variants  .\{0,24\}' "$slog"); heartbeat files $beat)"
# 7 (t87) slow, VKBRIDGE_PROBE_QUIET unset: no wait (the switch ships off, today's behaviour)
start unset "$SLOW"; waitfor "probe: bc_variants  " 120
step $(grep -q "probe: bc_variants  " "$slog" && ! grep -q "waits for a quiet device" "$slog"; echo $?) "7 slow, VKBRIDGE_PROBE_QUIET unset (ships off): no wait"
stop
[ $fails = 0 ] && echo "OK: 7 steps (bc_variants waits for a quiet device where transcoder builds are slow)" || { echo "FAILED: $fails of 7 steps"; exit 1; }
