#!/bin/bash
# Dual-source blending on a GPU without dualSrcBlend (server_emu_dualsrc.c over server_emu_compat.c), on the desktop
# driver with a server of its own (its own socket and cache directory; the switches go in <cache dir>/env).
# dualsrc_check draws src0 + dst * SRC1_COLOR (a tinted window over what is behind it), sub-pixel text's
# src0 + dst * (1 - SRC1_COLOR), a dual-source alpha, subtract and reverse subtract, two draws with one bind and
# a plain blend after them, and reads the pixels back:
#   1  as it is (the driver has dualSrcBlend): every case right, no emulation line;
#   2  dualSrcBlend missing (VKBRIDGE_FAKE_MISSING=dualsrc, as on Mali up to r44), the split off
#      (VKBRIDGE_DUALSRC_SPLIT=0: the first source's factor for the second's, as before): the glass case is wrong
#      (what is behind the window near black) - the shape of a Euro Truck Simulator 2 player log;
#   3  dualSrcBlend missing, the split on (default): every case right; the server names the process once per
#      device and counts the pipelines and draws at vkDestroyDevice; nothing approximated;
#   4  dualSrcBlend missing, "dualsrc_check fallbacks": the shapes two passes cannot draw exactly (a first-source
#      factor using the second source, a colour factor reading the destination alpha the first pass multiplies,
#      alpha to coverage, a fragment shader with a storage write) are all left to the approximation: none split;
#   5  the protocol hash is unchanged (server-side only).
#   6  dualSrcBlend missing: the guest is not offered VK_EXT_extended_dynamic_state3's colorBlendEquation (its dynamic
#      blend state would skip the split, and nothing rewrites the dynamic call's SRC1 factors); with the driver's own
#      dualSrcBlend (no fake) the feature is the driver's own, unchanged.
# The check's own cases (beyond the ones above): alpha forms (Unreal's coloured transmittance), a write mask, blend
# constants, MAX, a secondary command buffer, dynamic rendering, depth LESS with the write on (static and set at
# record time), a stencil op set at record time (write mask static and dynamic), occlusion queries.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-dualsrc-$$.sock
log=$work/server.log
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
      -u VKBRIDGE_FAKE_DRIVER_VERSION -u VKBRIDGE_ERRATA_PROBE -u VKBRIDGE_DUALSRC_SPLIT "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; echo "$out_run" | grep -E '^(FAIL|SKIP|INFO)' | sed 's/^/         /'; echo "$new" | grep -E 'dual-source|fatal|crash|signal' | cut -c1-300 | sed 's/^/         server: /'; fails=$((fails+1)); fi; }

# run <server env...>: a fresh server with that environment; $rc, $res (last line), $out_run (the check's lines),
# $new (the server's log lines)
run() {
  start "$@"
  timeout 120 "$out/dualsrc_check" $ARGS >$work/run.log 2>&1
  rc=$?
  res=$(tail -1 $work/run.log)
  out_run=$(cat $work/run.log)
  kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
  new=$(cat "$log"); : > "$log"
}

# 1
run VKBRIDGE_MODE=safe
[ $rc = 0 ] && ! echo "$new" | grep -q "dual-source blending"
step $? "the driver has dualSrcBlend: $res"
# 2
run VKBRIDGE_FAKE_MISSING=dualsrc VKBRIDGE_DUALSRC_SPLIT=0
g2=$(echo "$out_run" | grep "glass:")
[ $rc != 0 ] && echo "$g2" | grep -q "^FAIL glass" && echo "$new" | grep -q "dual-source blending approximated with the first source"
step $? "dualSrcBlend missing, split off (the old approximation): $res; $g2"
# 3
run VKBRIDGE_FAKE_MISSING=dualsrc
[ $rc = 0 ] && echo "$new" | grep -q "emulation: dual-source blending by dualsrc_check (pid [0-9]*): drawn in two passes" &&
  echo "$new" | grep -qE "emulation: dual-source blending: [0-9]+ pipeline\(s\) drawn in two passes \(([1-9][0-9]*) draw\(s\)\), 0 approximated" &&
  ! echo "$new" | grep -q "approximated with the first source"
step $? "dualSrcBlend missing, split on: $res; $(echo "$new" | grep -o 'dual-source blending: .*' | head -1)"
echo "$out_run" | grep -E '^(INFO|SKIP)' | sed 's/^/       /'
# 4
ARGS=fallbacks run VKBRIDGE_FAKE_MISSING=dualsrc
[ $rc = 0 ] && echo "$new" | grep -q "emulation: dual-source blending by dualsrc_check (pid [0-9]*) approximated with the first source" &&
  echo "$new" | grep -qE "emulation: dual-source blending: 0 pipeline\(s\) drawn in two passes \(0 draw\(s\)\), 4 approximated"
step $? "fallbacks: $res; $(echo "$new" | grep -o 'dual-source blending: .*' | head -1)"
# 5
grep -q "^#define VKB_PROTOCOL_HASH 0xe88f0e43c2b566b9ULL" ../common/gen/vkb_gen.h
step $? "protocol hash $(grep -o '0x[0-9a-f]*' ../common/gen/vkb_gen.h | head -1)"
# 6
ARGS=eds3 run VKBRIDGE_FAKE_MISSING=dualsrc
[ $rc = 0 ]
step $? "dualSrcBlend missing: dynamic colour blend equation not offered: $(echo "$out_run" | grep -o 'extendedDynamicState3ColorBlendEquation [01]' | head -1)"
ARGS=eds3 run VKBRIDGE_MODE=safe
if echo "$out_run" | grep -q 'extendedDynamicState3ColorBlendEquation 1' || echo "$out_run" | grep -q 'extendedDynamicState3ColorBlendEquation 0'; then
  # the driver's own answer: the check "fails" (rc 1) exactly when the feature is on
  { [ $rc = 0 ] && echo "$out_run" | grep -q 'ColorBlendEquation 0'; } || { [ $rc != 0 ] && echo "$out_run" | grep -q 'ColorBlendEquation 1'; }
  step $? "the driver has dualSrcBlend: the feature is the driver's own ($(echo "$out_run" | grep -o 'ColorBlendEquation [01]' | head -1))"
fi
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; [ -n "$KEEP" ] && echo "kept $work"; exit 1; fi
