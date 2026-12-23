#!/bin/bash
# A contained compiler crash is retried once, alone on its device, before its pipeline fails; module creation is never
# refused (a player log: Forza Horizon 4 on a Xiaomi Redmi Turbo 5 Max, Mali-G925 MC12 r49p1). Three SIGSEGV
# 0x40 at libGLES_mali.so+0x1f16be8 in vkCreateGraphicsPipelines on the compile runners, each with TWO compiles in flight on
# the device; the third poisoned it (POISON_AT 3), the next ten vkCreateShaderModule got VK_ERROR_DEVICE_LOST and the game
# died 10 s later on its own null write. Imitation (server_guard.c test_fault =race): a marked compile takes 300 ms, and one
# that begins while another marked compile is in flight faults at once. crash_contain_check --race R: R rounds of two marked
# graphics pipelines made at once on two threads, then a shader module and a plain pipeline.
#   1 three rounds (the player log's three crashes): every pipeline real (each crash's retry, alone, builds), the module
#     made, the plain pipeline real, no 'device poisoned'; one retry line and one 'built' outcome line per crash
#   2 the crash-count guard: nine rounds: the first six crashes are retried (built), the next three are not (the device's
#     contained crashes past VKBRIDGE_CRASH_RETRY_MAX, 6): those pipelines fail, the third of them poisons the device
#     (pipelines then -4), and a shader module is still made
#   3 a driver truly broken (=1, every marked compile faults; --broken 4): each crash's retry crashes too, one strike per
#     pipeline: pipelines 1-3 fail (-3), the device is poisoned at the third, pipeline 4 and the plain one get -4, six
#     CONTAINED lines (no seventh: a poisoned device asks the driver nothing), the module is made
#   4 VKBRIDGE_CRASH_RETRY=0: three rounds poison the device at the third crash as before (no retry line); the module is made
#   5 no crash (=race, the pipelines unmarked): every pipeline real, no CONTAINED, no retry line
# Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
fails=0
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-fh4retry-$$.sock
work=$(mktemp -d)
trap 'rm -rf "$work"; rm -f "$sock"' EXIT
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}
nrun=0
# run <client args> -- VAR=value...: a server of its own on a fresh cache, one client, the server gone
run() {
  local args=() envs=()
  while [ $# -gt 0 ] && [ "$1" != -- ]; do args+=("$1"); shift; done
  [ "$1" = -- ] && shift
  envs=("$@")
  rm -f "$sock"; rm -rf "$work/c"
  : > "$work/server.log"
  env VKBRIDGE_COMPILE_TIMEOUT_S=10 "${envs[@]}" VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/crash_contain_check" "${args[@]}" >"$work/t.log" 2>&1
  sleep 0.3
  alive=0; kill -0 $srv 2>/dev/null && alive=1
  kill $srv 2>/dev/null; wait $srv 2>/dev/null
  nrun=$((nrun + 1))
  cp "$work/server.log" "$work/run-$nrun.log"; cp "$work/t.log" "$work/client-$nrun.log"
  L=$work/server.log
  rounds=$(grep '^RESULT round\|^RESULT pipe' "$work/t.log" | awk '{print $4 ($5 ? "/" $5 : "")}' | tr '\n' ' ')
  module=$(grep -m1 '^RESULT module' "$work/t.log" | awk '{print $3}')
  normal=$(grep -m1 '^RESULT normal' "$work/t.log" | awk '{print $3}')
  contained=$(grep -c 'CONTAINED driver crash' "$L")
  poisoned=$(grep -c 'device poisoned' "$L")
  retries=$(grep -c 'contained compile crash on device [0-9]*: the same pipeline is asked again once, alone' "$L")
  built=$(grep -c 'retry after the crash: built' "$L")
  again=$(grep -c 'retry after the crash: crashed again' "$L")
  refused=$(grep -c 'vkCreateShaderModule failed' "$L")
}
step() { # step <n> <ok> <text>
  if [ "$2" = 1 ]; then echo "PASS step $1: $3"; else echo "FAIL step $1: $3"; fails=$((fails + 1)); fi
}
summary() { echo "rounds [$rounds] module=$module normal=$normal contained=$contained poisoned=$poisoned retries=$retries built=$built again=$again modules_refused=$refused alive=$alive"; }

# 1
run --race 3 -- VKBRIDGE_TEST_CRASH_PIPELINE=race
ok=0
[ "$rounds" = "real/real real/real real/real " ] && [ "$module" = ok0 ] && [ "$normal" = real ] && [ "$poisoned" = 0 ] &&
  [ "$contained" = 3 ] && [ "$retries" = 3 ] && [ "$built" = 3 ] && [ "$alive" = 1 ] && ok=1
step 1 $ok "three two-in-flight crashes: each retried alone and built, no poison, module made ($(summary))"
[ $ok = 1 ] || { tail -40 "$L"; }

# 2
run --race 9 -- VKBRIDGE_TEST_CRASH_PIPELINE=race
first6=$(echo "$rounds" | awk '{for (i = 1; i <= 6; i++) printf "%s ", $i}')
late3=$(echo "$rounds" | awk '{n = 0; for (i = 7; i <= 9; i++) n += ($i ~ /failed/); print n}')
ok=0
[ "$first6" = "real/real real/real real/real real/real real/real real/real " ] && [ "$late3" = 3 ] && [ "$module" = ok0 ] &&
  [ "$normal" = failed-4 ] && [ "$poisoned" = 1 ] && [ "$retries" = 6 ] && [ "$built" = 6 ] && [ "$alive" = 1 ] && ok=1
step 2 $ok "crash-count guard: 6 retried, the next 3 fail and poison, module still made ($(summary))"

# 3
run --broken 4 -- VKBRIDGE_TEST_CRASH_PIPELINE=1
ok=0
[ "$rounds" = "failed-3 failed-3 failed-3 failed-4 " ] && [ "$module" = ok0 ] && [ "$normal" = failed-4 ] && [ "$poisoned" = 1 ] &&
  [ "$contained" = 6 ] && [ "$retries" = 3 ] && [ "$again" = 3 ] && [ "$alive" = 1 ] && ok=1
step 3 $ok "a driver that always crashes: one strike per pipeline, poisoned at the third, six crashes in all, module made ($(summary))"

# 4
run --race 3 -- VKBRIDGE_TEST_CRASH_PIPELINE=race VKBRIDGE_CRASH_RETRY=0
r3=$(echo "$rounds" | awk '{print $3}')
ok=0
[ "$poisoned" = 1 ] && [ "$contained" = 3 ] && [ "$retries" = 0 ] && [ "$module" = ok0 ] && [ "$normal" = failed-4 ] &&
  echo "$r3" | grep -q failed && [ "$alive" = 1 ] && ok=1
step 4 $ok "VKBRIDGE_CRASH_RETRY=0: poisoned at the third crash as before, module still made ($(summary))"

# 5
run --race 3 0 -- VKBRIDGE_TEST_CRASH_PIPELINE=race
ok=0
[ "$rounds" = "real/real real/real real/real " ] && [ "$module" = ok0 ] && [ "$normal" = real ] && [ "$contained" = 0 ] &&
  [ "$retries" = 0 ] && [ "$alive" = 1 ] && ok=1
step 5 $ok "no crash: every pipeline the driver's, no retry ($(summary))"

if [ $fails = 0 ]; then echo "OK: fh4retry 5 of 5 steps"; else echo "FAILED: fh4retry $fails of 5 steps failed"; exit 1; fi
