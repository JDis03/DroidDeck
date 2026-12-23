#!/bin/bash
# The mem: line's heap split (11-21: on the S10+ RE8 castle 'heap 1199M' sat next to 'anon 146M'):
# '(anon N M + swap S M; heap never written >= U M)' from /proc/self/smaps_rollup. heap + mmapped = what the allocator holds for the server. A device holding 512 MB never written
# (VKBRIDGE_TEST_DEVICE_HOLD_UNTOUCHED=1) shows U >= 400; the same 512 MB written shows U < 100 and anon >= 500.
# Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}; work=$(mktemp -d); sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-heapsplit-$$.sock; srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; rm -rf "${work:?}"' EXIT
run() { local name=$1; shift; log=$work/$name.log; rm -f "$sock"
  env -u VKBRIDGE_TEST_DEVICE_HOLD_UNTOUCHED "$@" VKBRIDGE_TEST_DEVICE_HOLD_MB=512 VKBRIDGE_FAKE_MISSING=bc \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c-$name" >/dev/null 2>&1 & srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.1; done
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/pipebound_check" >/dev/null 2>&1 # holds its device ~7 s (memory lines)
  sleep 0.5; stop
  l=$(grep -o 'heap [0-9]*M (mmapped [0-9]*M; anon [0-9]*M + swap [0-9]*M; heap never written >= [0-9]*M)' "$log" | sort -t'>' -k2 | tail -1)
  heap=$(( $(echo "$l" | grep -o '^heap [0-9]*' | grep -o '[0-9]*' || echo 0) + $(echo "$l" | grep -o 'mmapped [0-9]*' | grep -o '[0-9]*' || echo 0) )); an=$(echo "$l" | grep -o 'anon [0-9]*M +' | grep -o '[0-9]*'); u=$(echo "$l" | grep -o '>= [0-9]*' | grep -o '[0-9]*'); }
run untouched VKBRIDGE_TEST_DEVICE_HOLD_UNTOUCHED=1
[ -n "$u" ] && [ "${heap:-0}" -ge 500 ] && [ "$u" -ge 400 ] && echo "  ok   never written: $l" || { echo "  FAIL never written: ${l:-no split on the mem: line}"; fails=$((fails+1)); }
run written
[ -n "$u" ] && [ "${heap:-0}" -ge 500 ] && [ "$u" -lt 100 ] && [ "${an:-0}" -ge 500 ] && echo "  ok   written: $l" || { echo "  FAIL written: ${l:-no split on the mem: line}"; fails=$((fails+1)); }
[ $fails = 0 ] && echo "OK: 2 steps (the mem: line tells heap in RAM from heap never written)" || { echo "FAILED: $fails of 2"; exit 1; }
