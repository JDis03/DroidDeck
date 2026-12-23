#!/bin/bash
# VKBRIDGE_TEST_DELAY_CMD / _MS / _REPEAT read from <cache dir>/env too (server_conn.c test_delay): on a device the server's own
# environment cannot be set, only that file, and the Elden Ring stream question (11-21: is our server stream on the
# frame's critical path?) needs a delay injected there. A server of its own with the switch ONLY in <cache dir>/env:
#   1  vkbridge-smoke runs and the server says 'test: vkEnumeratePhysicalDevices held 50 ms (VKBRIDGE_TEST_DELAY_CMD), every time';
#   2  without the file: no such line (off by default).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d); sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-tdelay-$$.sock; srv=
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "${KEEP:-}" ] || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
start() { # start <name>
  kill $srv 2>/dev/null; wait $srv 2>/dev/null; rm -f "$sock"; mkdir -p "$work/c-$1"
  [ -n "${2:-}" ] && printf '%s\n' VKBRIDGE_TEST_DELAY_CMD=vkEnumeratePhysicalDevices VKBRIDGE_TEST_DELAY_MS=50 VKBRIDGE_TEST_DELAY_REPEAT=1 > "$work/c-$1/env"
  env -u VKBRIDGE_TEST_DELAY_CMD -u VKBRIDGE_TEST_DELAY_MS -u VKBRIDGE_TEST_DELAY_REPEAT \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$1.log" --cache-dir "$work/c-$1" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.1; done
}
smoke() { env -u VKBRIDGE_TEST_DELAY_CMD -u VKBRIDGE_TEST_DELAY_MS VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/vkbridge-smoke" >/dev/null 2>&1; }
start on file; smoke; r=$?; sleep 0.3
[ $r = 0 ] && grep -q 'test: vkEnumeratePhysicalDevices held 50 ms (VKBRIDGE_TEST_DELAY_CMD), every time' "$work/on.log"
step $? "1 the switch from <cache dir>/env: $(grep -m1 -o 'test: .*held.*' "$work/on.log" || echo 'no held line')"
start off; smoke; r=$?; sleep 0.3
[ $r = 0 ] && ! grep -q 'VKBRIDGE_TEST_DELAY_CMD' "$work/off.log"
step $? "2 no file: no held line"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
