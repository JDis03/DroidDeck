#!/bin/bash
# Client-named buffers never alias (t112, tests/bufnames_check.c). vkCreateBuffer's *pBuffer is an output: an app may pass in what its
# variable held, often the buffer it made just before. The synchronous create sent those bytes and the server filed a stale client name
# (server_bufmap.c) for the new buffer: two buffers, one handle, the older one's copies landing in the newer one (pvbgra_test 5 of 8 with
# VKBRIDGE_BUFNAMES=1, 'copied 0,0,0'). bufnames_check: case 1 a synchronous first-of-class create after a named buffer, case 2 a create
# that is never named (a chain the fast create does not know); each buffer its own handle and its own vkCmdFillBuffer value read back.
# A server of its own per step:
#   1  VKBRIDGE_BUFNAMES=0  (no names: the control)
#   2  VKBRIDGE_BUFNAMES=1  (names after the first of a class: case 1 failed before t112)
#   3  VKBRIDGE_BUFNAMES=all (every nameable create named: case 2 failed before t112)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bufnames-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
trap 'exit 143' TERM INT HUP
fails=0 steps=0
for v in 0 1 all; do
  stop; rm -f "$sock"; rm -rf "$work/c"; mkdir -p "$work/c"
  env VKBRIDGE_PROBE_BUDGET_S=0 VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server-$v.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MAX_API VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= \
    VKBRIDGE_BUFNAMES=$v timeout 120 "$out/bufnames_check" >"$work/run-$v.log" 2>&1
  rc=$?
  stop
  steps=$((steps+1))
  # no buffer may come back with a name the server filed twice, nor the client see its tag on a driver buffer
  ! grep -q "live client name\|has the bridge's name tag" "$work/server-$v.log" "$work/run-$v.log" || rc=1
  res=$(grep "^case\|^OK\|^FAILED" "$work/run-$v.log" | tr '\n' ' ')
  if [ $rc = 0 ]; then echo "  ok   VKBRIDGE_BUFNAMES=$v: $res"; else echo "  FAIL VKBRIDGE_BUFNAMES=$v: $res"; fails=$((fails+1)); fi
done
[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps steps"
[ $fails = 0 ]
