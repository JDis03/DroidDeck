#!/bin/bash
# Device-settable VKBRIDGE_ switches must reach the server from <cache dir>/env (the only way settings land on a device; plain
# getenv() never saw them: two A/B arms ran without their switch on the G720 tablet, 11-30). Each switch below goes ONLY in the env
# file (the server's environment has none of them) and its proof line must be in the log:
#   VKBRIDGE_DEBUG=1, VKBRIDGE_HEAPKIND=0, VKBRIDGE_RT_SPLIT=0, VKBRIDGE_DESCREC=0, VKBRIDGE_LIVE=0, VKBRIDGE_CMDSTATE_2FORMS=0
#   (bcn_check on the Mali-like profile with BC decoded: a compute client) and VKBRIDGE_LEFT_RECLAIM_DELAY_MS=50 (leftproc_check
#   stoppedmem: a stopped device's give-back after the program's exit).
# Left on plain getenv on purpose (host tests only, never device settings): VKBRIDGE_FAKE_* and VKBRIDGE_TEST_*; VKBRIDGE_SOCKET,
# _SERVER_LOG, _SERVER_VULKAN, _CACHE_DIR (they say where the env file is); VKBRIDGE_PROBE_REEXEC (set by the server itself, fix/t127).
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
LVP=/usr/share/vulkan/icd.d/lvp_icd.json
work=$(mktemp -d)
trap 'kill $srv 2>/dev/null; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0
chk() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
start() { # $1 name, $2 env-file text, rest = server env (TEST_ only)
  name=$1 text=$2; shift 2
  mkdir -p "$work/c-$name"; printf '%s\n' "$text" >"$work/c-$name/env"
  sock=$work/$name.sock; log=$work/$name.log
  env VKBRIDGE_PROBE=0 "$@" VK_DRIVER_FILES=${VKB_HOST_ICD:-$LVP} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
stop() { kill $srv 2>/dev/null; wait $srv 2>/dev/null; }
cli() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$@"; }


start a "VKBRIDGE_DEBUG=1
VKBRIDGE_HEAPKIND=0
VKBRIDGE_RT_SPLIT=0
VKBRIDGE_DESCREC=0
VKBRIDGE_LIVE=0" VKBRIDGE_FAKE_DRIVER=arm
cli "$out/noattach_check" >"$work/a.out" 2>&1; sleep 0.5; stop
for p in "switch VKBRIDGE_DEBUG=1 (env file)" "switch VKBRIDGE_HEAPKIND=0" "switch VKBRIDGE_RT_SPLIT=0" \
         "descriptor update records for the crash line: off (VKBRIDGE_DESCREC=0)" "live switches off (VKBRIDGE_LIVE=0)"; do
  grep -qF "$p" "$work/a.log"; chk $? "$p"
done

# CMDSTATE_2FORMS: bcstate_check v2 (BC upload, 2-form binds) on lvp with BC missing
start b "VKBRIDGE_CMDSTATE_2FORMS=0" VKBRIDGE_FAKE_MISSING=bc
cli "$out/bcstate_check" v2 >"$work/b.out" 2>&1; sleep 0.3; stop
grep -q "compute state: 2-forms not tracked (VKBRIDGE_CMDSTATE_2FORMS=0)" "$work/b.log"; chk $? "VKBRIDGE_CMDSTATE_2FORMS=0 (env file): 2-forms not tracked"

start c "VKBRIDGE_LEFT_RECLAIM_DELAY_MS=50" VKBRIDGE_TEST_CRASH_ONCE=1 VKBRIDGE_TEST_CRASH_CMD=vkEndCommandBuffer
cli "$out/leftproc_check" stoppedmem >"$work/c.out" 2>&1; sleep 2; stop
grep -qF "switch VKBRIDGE_LEFT_RECLAIM_DELAY_MS=50" "$work/c.log"; chk $? "switch VKBRIDGE_LEFT_RECLAIM_DELAY_MS=50 (env file or environment)"

[ $fails = 0 ] && echo "OK: every listed switch reached the server from <cache dir>/env" || { echo "FAILED: $fails"; exit 1; }
