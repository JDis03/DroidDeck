#!/bin/bash
# Half-Life's flashlight through Zink on the bridge (player logs, Tab S9 FE Mali-G68 r38p1).
# tests/gl/gllightmap.py draws a GoldSrc-like world: 512 surfaces on
# 32 lightmap pages; the surfaces the light touches get their page's rows written with
# glTexSubImage2D just before they are drawn (GoldSrc's multitexture order), so the page is one the
# frame already drew with. What each such write costs is counted per frame from the client's
# server's work line for the process (server_conn.c vkb_srv_count_work; the perf lines carry the same per window,
# perfdiag_test step 12) and the client's request totals (VKBRIDGE_STATS, at exit):
#     1  no lit surface: one render pass a frame, no staging buffers
#     2  64 lit surfaces, GoldSrc's order: a render pass, a buffer-to-image copy and two vkCreateBuffer
#        more for each write; no more submits than step 1 (no flush per write)
#     3  the same 64 writes before the frame's first draw: no render pass split; the same picture as 2
# r38p1 job manager imitated (the player's driver), lavapipe by default (VKB_HOST_ICD): counts, not times.
# HLFLASH_EXPECT_FIX=1: step 2 must show no split (what a fix has to reach; red until then).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
work=$(mktemp -d)
unset VKB_SERVER_PID
export VKB_HOST_ICD=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
export VKBRIDGE_SOCKET=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-hlflash-$$.sock VKB_SERVER_LOG=$work/server.log
trap '[ -n "$VKB_SERVER_PID" ] && kill $VKB_SERVER_PID 2>/dev/null; rm -f "$VKBRIDGE_SOCKET"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
FRAMES=${HLFLASH_FRAMES:-60} LIT=64
VKB_MISSING_ADD=dynrend,multidraw,vidyn VKB_SERVER_ENV="VKBRIDGE_FAKE_DRIVER_VERSION=r38p1:jm VKBRIDGE_MODE=performance VKBRIDGE_TEST_PERF_PERIODS=0.5,2" \
  . ./mali_env.sh >/dev/null
# run <name> <mode> <lit>: per frame, from the server's "work:" line of that process (render passes begun, buffer-to-image
# copies, vkCreateBuffer, submits; server_conn.c vkb_srv_count_work); the client's request totals at exit kept beside them
run() {
  MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink LIBGL_ALWAYS_SOFTWARE=1 VKBRIDGE_STATS=100000 \
    timeout 300 python3 -I ../tests/gl/gllightmap.py "$2" "$3" "$FRAMES" "$work/$1.bin" >"$work/$1.log" 2>&1
  local rc=$? pid
  grep -o 'RESULT.*' "$work/$1.log" | tail -1 >"$work/$1.res"
  pid=$(grep -o ' pid=[0-9]*' "$work/$1.res" | cut -d= -f2)
  for _ in $(seq 100); do grep -q "work: pid=${pid:-x} " "$VKB_SERVER_LOG" && break; sleep 0.05; done
  grep -o "work: pid=${pid:-x} .*" "$VKB_SERVER_LOG" | tail -1 | tr ' ' '\n' | grep '=' >"$work/$1.cnt"
  grep -oE 'vk[A-Za-z0-9]+ +[0-9]+ sync +[0-9]+ async' "$work/$1.log" | awk '{print $1 "=" $2 + $4}' >>"$work/$1.cnt"
  return $rc
}
# n <name> <key...>: the sum of those counts, per frame (1 decimal; a request under 100 calls is not in the client's totals: 0)
n() { local f=$1; shift; awk -F= -v fr="$FRAMES" -v want=" $* " 'index(want, " " $1 " ") {s += $2} END {printf "%.1f", s / fr}' "$work/$f.cnt"; }
counts() {
  echo "render passes $(n "$1" rpasses), copies $(n "$1" b2i_copies), vkCreateBuffer $(n "$1" buf_creates), submits $(n "$1" submits)"
}
ge() { awk -v a="$1" -v b="$2" 'BEGIN {exit !(a + 0 >= b + 0)}'; }
le() { awk -v a="$1" -v b="$2" 'BEGIN {exit !(a + 0 <= b + 0)}'; }
# 1
run none mtex 0; rc=$?
c0=$(counts none)
# (its copies and buffers are the 48 textures' first uploads, at the start: steps 2 and 3 count over it)
[ $rc = 0 ] && grep -q '^RESULT ok' "$work/none.res" && le "$(n none rpasses)" 2
step $? "no lit surface: $c0 per frame; $(cat "$work/none.res")"
# 2
run mtex mtex $LIT; rc=$?
c1=$(counts mtex)
rp1=$(n mtex rpasses) rp0=$(n none rpasses)
extra=$(awk -v a="$rp1" -v b="$rp0" 'BEGIN {printf "%.1f", a - b}')
sub0=$(n none submits) sub1=$(n mtex submits)
if [ "${HLFLASH_EXPECT_FIX:-0}" = 1 ]; then
  [ $rc = 0 ] && le "$extra" 1
  step $? "$LIT lit surfaces, GoldSrc's order, a fix expected: $c1 per frame (render passes +$extra over step 1; want <= 1)"
else
  [ $rc = 0 ] && grep -q '^RESULT ok' "$work/mtex.res" && ge "$extra" $((LIT * 3 / 4)) && ge "$(n mtex buf_creates)" $((LIT * 2 * 9 / 10)) \
    && le "$sub1" "$(awk -v a="$sub0" 'BEGIN {print a + 0.5}')"
  step $? "$LIT lit surfaces, GoldSrc's order: $c1 per frame (render passes +$extra over step 1; submits $sub0 -> $sub1)"
fi
# 3
run batched batched $LIT; rc=$?
c2=$(counts batched)
rp2=$(n batched rpasses)
[ $rc = 0 ] && le "$rp2" "$(awk -v a="$rp0" 'BEGIN {print a + 1}')" && cmp -s "$work/mtex.bin" "$work/batched.bin"
step $? "the same writes before the first draw: $c2 per frame; picture $(cmp -s "$work/mtex.bin" "$work/batched.bin" && echo same as step 2 || echo DIFFERENT)"
kill $VKB_SERVER_PID 2>/dev/null; wait $VKB_SERVER_PID 2>/dev/null; unset VKB_SERVER_PID
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
