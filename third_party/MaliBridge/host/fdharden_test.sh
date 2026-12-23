#!/bin/bash
# fdharden: the client's bridge sockets survive a library that closes fds it does not own (Mesa's DRI3 error path;
# tests/fdharden_check.c). Runs on lavapipe only (VKB_HOST_ICD overrides; never the PC's real GPU in a test of this kind).
# Modes: pipe (the closed number becomes a pipe's read end), closed, both (every number of every connection: device lost, no hang). Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$work"/*.sock; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
for mode in pipe closed both mid; do
  sock=$work/$mode.sock
  env VKBRIDGE_PROBE=0 VK_DRIVER_FILES=$icd VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$mode.log" --cache-dir "$work/c-$mode" >/dev/null 2>"$work/$mode.err" &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
  VKBRIDGE_SOCKET=$sock VKBRIDGE_CLIENT_LOG="$work/$mode.client.log" VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= \
    timeout 60 "$out/fdharden_check" $mode >"$work/$mode.check" 2>&1
  rc=$?
  cat "$work/$mode.check" | grep -v '^OK:\|^FAILED:' | sed "s/^/    [$mode] /"
  kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
  grep -q '^OK:' "$work/$mode.check" && [ $rc = 0 ]
  ok=$?
  if [ $mode = mid ] && grep -q 'bad message magic' "$work/$mode.log" "$work/$mode.client.log" "$work/$mode.check" 2>/dev/null; then echo '    [mid] FAIL: stream desync (bad message magic in a log)'; ok=1; fi
  step $ok "$mode: $(tail -1 "$work/$mode.check") (non-socket lines: $(cat "$work/$mode.client.log" "$work/$mode.check" 2>/dev/null | grep -c "non-socket"))"
  grep -h 'non-socket\|bridge socket' "$work/$mode.client.log" 2>/dev/null | head -3 | sed "s/^/    [$mode client] /"
done
[ $fails = 0 ] && echo "OK: fdharden_test $steps steps" || echo "FAILED: fdharden_test $fails of $steps"
[ $fails = 0 ]
