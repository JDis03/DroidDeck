#!/bin/bash
# VKBRIDGE_MEMWHO (11-21, RAM lever 1 diagnostic): with VKBRIDGE_MEMWHO=pipebound the server prints one 'memwho:' line per
# allocation / image / buffer of the pipebound_check process (it makes buffers + memory) and its frees; without the switch none.
# Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}; work=$(mktemp -d); sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-memwho-$$.sock; srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; rm -rf "${work:?}"' EXIT
run() { local name=$1; shift; log=$work/$name.log; rm -f "$sock"
  env -u VKBRIDGE_MEMWHO "$@" VKBRIDGE_FAKE_MISSING=bc VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c-$name" >/dev/null 2>&1 & srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.1; done
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/pipebound_check" >"$work/$name.out" 2>&1; rc=$?
  sleep 0.5; stop; }
run off
n=$(grep -c 'memwho:' "$work/off.log"); [ "$rc" = 0 ] && [ "$n" = 0 ] && echo "  ok   off: 0 memwho lines" || { echo "  FAIL off (rc $rc, $n lines)"; fails=$((fails+1)); }
run on VKBRIDGE_MEMWHO=pipebound
a=$(grep -c 'memwho: pipebound[^ ]* pid [0-9]* alloc ' "$work/on.log"); b=$(grep -c 'memwho: pipebound[^ ]* pid [0-9]* buffer .* usage 0x' "$work/on.log")
f=$(grep -c 'memwho: pipebound[^ ]* pid [0-9]* free ' "$work/on.log"); bf=$(grep -c 'memwho: pipebound[^ ]* pid [0-9]* buffer freed 0x' "$work/on.log"); bb=$(grep -c 'memwho: pipebound[^ ]* pid [0-9]* bind buffer 0x[0-9a-f]* mem 0x' "$work/on.log")
[ "$rc" = 0 ] && [ "$a" -gt 0 ] && [ "$b" -gt 0 ] && [ "$f" -gt 0 ] && [ "$bf" -gt 0 ] && [ "$bb" -gt 0 ] && grep -q "memwho: logging every allocation" "$work/on.log" &&
  echo "  ok   on: $a allocs, $b buffers, $f frees, $bf buffer frees, $bb buffer binds" || { echo "  FAIL on (rc $rc, allocs $a buffers $b frees $f buffer frees $bf binds $bb)"; fails=$((fails+1)); }
[ $fails = 0 ] && echo "OK: 2 steps (memwho lines only with the switch)" || { echo "FAILED: $fails of 2"; exit 1; }
