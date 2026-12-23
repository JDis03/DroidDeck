#!/bin/bash
# LAZYPIPE step 1, the count mode (11-20): per device, what a lazy pipeline layer could defer - creates that a cache
# already holds (found) and that the game never binds. pipebound_check makes 8 compute pipelines (one create info, so one
# key: 1 new + 7 found in run 1 from the cache the first went into), binds 3 of them, holds 7 s, ends its device. Two server
# runs over one cache dir: run 1 learns, run 2 finds all 8 in the program's file. The device-end line must read
#   run 1: 'lazy pipelines (count), device N: 8 creates: 8 keyed (1 key, 7 repeats), found 7, new 1, app cache 0, unkeyed 0;
#           bound 3 (found 3, new 0); found and never bound 4'
#   run 2: '... 8 keyed (1 key, 7 repeats), found 8, new 0 ...; bound 3 (found 3, new 0); found and never bound 5'
# VKBRIDGE_LAZY_PIPES=0: no such line. A server of its own on the desktop driver. Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-lazycount-$$.sock
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "${work:?}"' EXIT
mkdir -p "$work/c"
run() { # <name> [server env...]
  local name=$1; shift
  log=$work/$name.log; rm -f "$sock"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_LAZY_PIPES "$@" \
      VKBRIDGE_FAKE_MISSING=bc VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/pipebound_check" >"$work/$name.out" 2>&1; rc=$?
  for _ in $(seq 50); do grep -q 'lazy pipelines (count)' "$log" && break; sleep 0.1; done
  sleep 0.5; stop
}
want() { # <name> <pattern> <what>
  local l; l=$(grep -o 'lazy pipelines (count), device [0-9]*: .*' "$work/$1.log" | tail -1)
  if [ "$rc" = 0 ] && echo "$l" | grep -q -- "$2"; then echo "  ok   $3: $l"; else echo "  FAIL $3 (check rc $rc): wanted '$2', got '${l:-no line}'"; fails=$((fails+1)); fi
}
run r1
want r1 ': 8 creates: 8 keyed (1 key, 7 repeats), found 7, new 1, app cache 0, unkeyed 0; bound 3 (found 3, new 0); found and never bound 4' "run 1 (learn)"
run r2
want r2 ': 8 creates: 8 keyed (1 key, 7 repeats), found 8, new 0, app cache 0, unkeyed 0; bound 3 (found 3, new 0); found and never bound 5' "run 2 (all in the file)"
# exact mode (VKBRIDGE_LAZY_PIPES=exact): a repeat counts as exact only when the whole create info (layout and render pass
# handles included, shader code by its hash) is the same: 8 from one create info = 7 exact; with a second, identical layout
# for pipelines 4-7 = 1 key, 7 repeats, 6 exact (3 + 3)
run r4 VKBRIDGE_LAZY_PIPES=exact
want r4 ': 8 creates: 8 keyed (1 key, 7 repeats, 7 exact), found 8, new 0,' "exact mode, one create info"
PB_TWO_LAYOUTS=1 run r5 VKBRIDGE_LAZY_PIPES=exact
want r5 ': 8 creates: 8 keyed (1 key, 7 repeats, 6 exact), found 8, new 0,' "exact mode, two layouts (same key, not the same create info)"
run r3 VKBRIDGE_LAZY_PIPES=0
if [ "$rc" = 0 ] && ! grep -q 'lazy pipelines' "$work/r3.log"; then echo "  ok   VKBRIDGE_LAZY_PIPES=0: no line"; else echo "  FAIL VKBRIDGE_LAZY_PIPES=0 (rc $rc): a line was printed"; fails=$((fails+1)); fi
[ $fails = 0 ] && echo "OK: 5 steps (lazy pipeline count per device)" || { echo "FAILED: $fails of 5 steps"; exit 1; }
