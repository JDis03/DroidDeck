#!/bin/bash
# The compile guard's copies of shader module code (server_guard.c), a server of its own per step, with
# tests/memgrind_check.c making distinct shader modules of 16 KB and a compute pipeline from each; the
# "shader code kept K/N" figure at the end of the server's memory line:
#   1  modules destroyed right after their pipeline (DXVK, vkd3d-proton): the code kept is under 4 MB
#      (the guard kept every module's code until a 96 MB ring dropped it: ~47 MB for 3000);
#   2  modules kept (Zink, Steam's shader pre-caching): the code stays while they live (over 40 MB, a stuck
#      compile's fallback and the stuck-spirv dump read it) and is gone once the client destroyed them (under 4 MB);
#   3  a client ending with _exit() and its 2000 modules left alive (fossilize_replay, a killed game): the
#      server cleans its device up, and the code goes with it (under 4 MB; the guard's records were never told before);
#   4  VKBRIDGE_GUARD_KEEP_CODE=1: as before, the destroyed modules' code stays (over 40 MB kept).
# All the server's copies of module code, and the driver's own modules ('shader code held K (unique K, N refs), driver
# modules L live' at the end of the memory line), under the Mali profile (clip/cull distance emulation keeps every
# module's code too):
#   5  3000 modules of 16 KB kept: the code held is at most 1.2 x the distinct code (one copy, not one per layer)
#      and no driver module is alive between pipelines (made for a pipeline, destroyed right after);
#   6  4 clients making the same 3000 modules at once (Steam's pre-cache replayers): at most 1.2 x ONE client's code;
#   7  a client ending with _exit() and its 2000 modules alive: 1.2 x while it runs, under 4 MB after its device's
#      clean-up, no driver module left;
#   8  3000 modules with the code store's hash forced to one value (VKBRIDGE_TEST_CODE_HASH=1): distinct code is
#      never taken for the same code (unique = the distinct code), still at most 1.2 x;
#   9  VKBRIDGE_LAZY_MODULES=0 VKBRIDGE_SHARED_CODE=0: the old behaviour back (a driver module per live module, a
#      copy per layer), said at the device's creation;
#  10  3000 GRAPHICS modules kept (vertex + fragment pairs, a graphics pipeline each; the S10+'s pre-cache replay: ~140 KB of
#      driver memory per live graphics module, 'shader 16762/2467M'): no driver module alive between pipelines; the code
#      held at most 1.6 x (the clip emulation keeps the vertex shaders' own code beside the demoted code the driver gets);
#  11  the same with VKBRIDGE_LAZY_MODULES=0: a driver module per live module (3000), as before.
# The counters decide: the server's anonymous memory is printed, but lavapipe's own JIT moves it by more.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-memory-$$.sock
srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
start() { # start <name> [env...]
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_MEM_STATS -u VKBRIDGE_GUARD_KEEP_CODE \
      -u VKBRIDGE_LAZY_MODULES -u VKBRIDGE_SHARED_CODE -u VKBRIDGE_TEST_CODE_HASH "$@" VKBRIDGE_PROBE=0 \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.1; done
}
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_SYNC
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
anon_kb() { awk '/^RssAnon:/ {print $2}' /proc/$srv/status 2>/dev/null; }
# kept_kb <log>: the last "shader code kept" figure in KB (empty: the line has no such field)
kept_kb() { grep -o "shader code kept [0-9]*K" "$1" | tail -1 | grep -o '[0-9]*'; }
# held <log>: "K U R L" from the last 'shader code held K (unique U, R refs), driver modules L live' (empty: no such field)
held() { grep -o "shader code held [0-9]*K (unique [0-9]*K, [0-9]* refs), driver modules [0-9]* live" "$1" | tail -1 | tr -dc '0-9 ' | tr -s ' ' | sed 's/^ //'; }
MALI=bc,clip,cull,divisor,maint5,depthclip,push,robustness2,dualsrc,fillmode,multiviewport,maint6,desclimits,opaquefd,lazymem,dmabuflinear,planarext
# within <KB> <bytes> <factor x10>: KB <= factor/10 x bytes
within() { [ -n "$1" ] && [ $(( $1 * 1024 * 10 )) -le $(( $2 * $3 )) ]; }
# run <name> <memgrind args>: $kept (KB, a memory line after the work), $kept_after (KB, after the client ended), $grew (MB anon), $rc
run() {
  local name=$1; shift
  start "$name" $RUN_ENV
  local before; before=$(anon_kb)
  "$out/memgrind_check" "$@" >$work/$name.out 2>&1 &
  local cl=$!
  for _ in $(seq 900); do grep -q '^MODULES' $work/$name.out 2>/dev/null && break; kill -0 $cl 2>/dev/null || break; sleep 0.1; done
  grew=$(( ($(anon_kb) - before) / 1024 ))
  sleep 5.5 # one memory line (every 5 s) after the work
  kept=$(kept_kb "$log")
  read -r h_k h_u h_r h_l <<<"$(held "$log")"
  bytes=$(grep -o '^MODULES [0-9]* bytes=[0-9]*' $work/$name.out | grep -o '[0-9]*$')
  wait $cl; rc=$?
  sleep 5.5
  kept_after=$(kept_kb "$log")
  read -r a_k a_u a_r a_l <<<"$(held "$log")"
}

# 1
run destroyed --modules 3000 --kb 16 --hold 7
[ $rc = 0 ] && [ -n "$kept" ] && [ "$kept" -lt 4096 ]
step $? "1 3000 modules destroyed after use: shader code kept ${kept:-(no field)} KB, anonymous memory +${grew} MB ($(tail -1 $work/destroyed.out))"

# 2
run kept --modules 3000 --kb 16 --keep --hold 7
[ $rc = 0 ] && [ "${kept:-0}" -gt 40960 ] && [ -n "$kept_after" ] && [ "$kept_after" -lt 4096 ]
step $? "2 3000 modules kept: shader code kept ${kept:-(no field)} KB while they live, ${kept_after:-(no field)} KB once destroyed"

# 3
run leftovers --modules 2000 --kb 16 --keep --no-destroy --hold 7
# the driver's modules destroyed by the clean-up beneath the layers, or (driver modules made only for pipelines) none in
# the driver and the bottom layer's records of them let go
swept=$(grep -c -e "left alive by its process, destroyed before the device: .*2000 shader module" \
  -e "the code of 2000 shader module(s) its process did not destroy let go (none of them a driver module)" "$log")
[ $rc = 0 ] && [ "${kept:-0}" -gt 25600 ] && [ -n "$kept_after" ] && [ "$kept_after" -lt 4096 ] && [ "$swept" = 1 ]
step $? "3 client ends leaving 2000 modules: shader code kept ${kept:-(no field)} KB while it ran, ${kept_after:-(no field)} KB after its device's clean-up ($swept clean-up line)"

# 4
RUN_ENV=VKBRIDGE_GUARD_KEEP_CODE=1 run keepcode --modules 3000 --kb 16 --hold 7
RUN_ENV=
[ $rc = 0 ] && [ "${kept:-0}" -gt 40960 ] && grep -q "VKBRIDGE_GUARD_KEEP_CODE" "$log"
step $? "4 VKBRIDGE_GUARD_KEEP_CODE=1: 3000 modules destroyed after use, shader code kept ${kept:-(no field)} KB (the old behaviour)"

# 5
RUN_ENV=VKBRIDGE_FAKE_MISSING=$MALI run mali_kept --modules 3000 --kb 16 --keep --hold 7
RUN_ENV=
[ $rc = 0 ] && within "$h_k" "${bytes:-0}" 12 && [ "$h_l" = 0 ]
step $? "5 Mali profile, 3000 modules of 16 KB kept: shader code held ${h_k:-(no field)} KB (unique ${h_u:-?} KB, ${h_r:-?} refs) for $(( ${bytes:-0} / 1024 )) KB of distinct code (limit 1.2 x), driver modules ${h_l:-?} live (limit 0)"

# 6
start replayers VKBRIDGE_FAKE_MISSING=$MALI
cls=
for i in 1 2 3 4; do "$out/memgrind_check" --modules 3000 --kb 16 --keep --hold 12 >$work/replayers-$i.out 2>&1 & cls="$cls $!"; done
for _ in $(seq 1200); do [ "$(cat $work/replayers-*.out 2>/dev/null | grep -c '^MODULES')" = 4 ] && break; sleep 0.1; done
sleep 5.5
read -r h_k h_u h_r h_l <<<"$(held "$log")"
bytes=$(grep -o '^MODULES [0-9]* bytes=[0-9]*' $work/replayers-1.out | grep -o '[0-9]*$')
rc=0; for c in $cls; do wait $c || rc=1; done
[ $rc = 0 ] && within "$h_k" "${bytes:-0}" 12
step $? "6 Mali profile, 4 clients making the same 3000 modules at once: shader code held ${h_k:-(no field)} KB (unique ${h_u:-?} KB, ${h_r:-?} refs) for ONE client's $(( ${bytes:-0} / 1024 )) KB (limit 1.2 x), driver modules ${h_l:-?} live"

# 7
RUN_ENV=VKBRIDGE_FAKE_MISSING=$MALI run mali_leftovers --modules 2000 --kb 16 --keep --no-destroy --hold 7
RUN_ENV=
[ $rc = 0 ] && within "$h_k" "${bytes:-0}" 12 && [ -n "$a_k" ] && [ "$a_k" -lt 4096 ] && [ "$a_l" = 0 ]
step $? "7 Mali profile, client ends leaving 2000 modules: shader code held ${h_k:-(no field)} KB for $(( ${bytes:-0} / 1024 )) KB while it ran (limit 1.2 x), ${a_k:-(no field)} KB and ${a_l:-?} driver modules after its device's clean-up"

# 8
RUN_ENV="VKBRIDGE_FAKE_MISSING=$MALI VKBRIDGE_TEST_CODE_HASH=1" run mali_collide --modules 3000 --kb 16 --keep --hold 7
RUN_ENV=
[ $rc = 0 ] && within "$h_k" "${bytes:-0}" 12 && [ -n "$h_u" ] && [ $(( h_u * 1024 * 100 )) -ge $(( ${bytes:-0} * 95 )) ] && grep -q "VKBRIDGE_TEST_CODE_HASH" "$log"
step $? "8 Mali profile, every code's hash forced equal: shader code held ${h_k:-(no field)} KB, unique ${h_u:-?} KB for $(( ${bytes:-0} / 1024 )) KB of distinct code (unique must be all of it)"

# 9
RUN_ENV="VKBRIDGE_FAKE_MISSING=$MALI VKBRIDGE_LAZY_MODULES=0 VKBRIDGE_SHARED_CODE=0" run mali_old --modules 3000 --kb 16 --keep --hold 7
RUN_ENV=
[ $rc = 0 ] && [ -n "$h_k" ] && [ $(( h_k * 1024 * 10 )) -ge $(( ${bytes:-0} * 18 )) ] && [ "${h_l:-0}" -ge 3000 ] && grep -q "kept as long as the app's (VKBRIDGE_LAZY_MODULES=0)" "$log" && grep -q "a copy per holder (VKBRIDGE_SHARED_CODE=0)" "$log"
step $? "9 VKBRIDGE_LAZY_MODULES=0 VKBRIDGE_SHARED_CODE=0: shader code held ${h_k:-(no field)} KB for $(( ${bytes:-0} / 1024 )) KB (a copy per layer: 1.8 x or more), driver modules ${h_l:-?} live (one per module), both switches named in the log"

# 10
RUN_ENV=VKBRIDGE_FAKE_MISSING=$MALI run mali_gfx --modules 3000 --kb 16 --keep --graphics --hold 7
RUN_ENV=
[ $rc = 0 ] && within "$h_k" "${bytes:-0}" 16 && [ "$h_l" = 0 ]
step $? "10 Mali profile, 3000 graphics modules of 16 KB kept: shader code held ${h_k:-(no field)} KB (unique ${h_u:-?} KB, ${h_r:-?} refs) for $(( ${bytes:-0} / 1024 )) KB of distinct code (limit 1.6 x), driver modules ${h_l:-?} live (limit 0)"

# 11
RUN_ENV="VKBRIDGE_FAKE_MISSING=$MALI VKBRIDGE_LAZY_MODULES=0" run mali_gfx_old --modules 3000 --kb 16 --keep --graphics --hold 7
RUN_ENV=
[ $rc = 0 ] && [ "${h_l:-0}" -ge 3000 ]
step $? "11 VKBRIDGE_LAZY_MODULES=0, the same graphics modules: driver modules ${h_l:-?} live (one per module), shader code held ${h_k:-(no field)} KB"

stop
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
