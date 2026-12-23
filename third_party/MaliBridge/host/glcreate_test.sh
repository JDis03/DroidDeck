#!/bin/bash
# GL buffer churn through Zink on the bridge (Project DIVA AFT on a POCO X8 Pro, a player log 2026-11-27: the GL thread waited
# 3725 ms in 10 s on 44740 vkCreateBuffer round trips; Half-Life's dips,: 12369 a window). Zink makes a new
# VkBuffer for every glBufferData orphan of a busy buffer and for every staging write into one; each vkCreateBuffer is a synchronous round trip
# (client/memory.c create_buffer -> vkb_wire_vkCreateBuffer). tests/gl/glorphan.py draws <draws> times a frame with:
#     1  none:    one buffer, no churn (the control: what setup costs)
#     2  orphan:  glBufferData(same size, NULL) + glBufferSubData + draw, per draw
#     3  subdata: glBufferSubData into the buffer drawn just before, per draw
# The client's request totals (VKBRIDGE_STATS, at exit: "vkCreateBuffer N sync M async") give the round trips; the server's work line
# (server_conn.c vkb_srv_count_work) gives the creates that happened either way. lavapipe by default (VKB_HOST_ICD): counts, not times.
# Wanted: steps 2 and 3 add 0 vkCreateBuffer round trips a frame over step 1, with as many creates
# as before on the server and the same picture. RED until the client names its buffers (RED on today's code: round trips per frame measured).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
export VKBRIDGE_BUFNAMES=${VKBRIDGE_BUFNAMES:-1}  # names are opt-in; this test is about them
work=$(mktemp -d)
unset VKB_SERVER_PID
export VKB_HOST_ICD=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
export VKBRIDGE_SOCKET=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-glcreate-$$.sock VKB_SERVER_LOG=$work/server.log
trap '[ -n "$VKB_SERVER_PID" ] && kill $VKB_SERVER_PID 2>/dev/null; rm -f "$VKBRIDGE_SOCKET"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
FRAMES=${GLCREATE_FRAMES:-60} DRAWS=${GLCREATE_DRAWS:-64}
VKB_MISSING_ADD=dynrend,multidraw,vidyn VKB_SERVER_ENV="VKBRIDGE_FAKE_DRIVER_VERSION=r38p1:jm VKBRIDGE_MODE=performance VKBRIDGE_TEST_PERF_PERIODS=0.5,2" \
  . ./mali_env.sh >/dev/null
# run <name> <mode>: the client's request totals and the server's work line of that process
run() {
  MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink LIBGL_ALWAYS_SOFTWARE=1 VKBRIDGE_STATS=100000 \
    timeout 300 python3 -I ../tests/gl/glorphan.py "$2" "$DRAWS" "$FRAMES" "$work/$1.bin" >"$work/$1.log" 2>&1
  local rc=$? pid
  grep -o 'RESULT.*' "$work/$1.log" | tail -1 >"$work/$1.res"
  pid=$(grep -o ' pid=[0-9]*' "$work/$1.res" | cut -d= -f2)
  for _ in $(seq 100); do grep -q "work: pid=${pid:-x} " "$VKB_SERVER_LOG" && break; sleep 0.05; done
  grep -o "work: pid=${pid:-x} .*" "$VKB_SERVER_LOG" | tail -1 | tr ' ' '\n' | grep '=' >"$work/$1.cnt"
  grep -oE 'vk[A-Za-z0-9]+ +[0-9]+ sync +[0-9]+ async' "$work/$1.log" | awk '{print "sync_" $1 "=" $2 "\nasync_" $1 "=" $4}' >>"$work/$1.cnt"
  return $rc
}
# n <name> <key>: that count per frame (1 decimal)
n() { awk -F= -v fr="$FRAMES" -v k="$2" '$1 == k {s += $2} END {printf "%.1f", s / fr}' "$work/$1.cnt"; }
le() { awk -v a="$1" -v b="$2" 'BEGIN {exit !(a + 0 <= b + 0)}'; }
ge() { awk -v a="$1" -v b="$2" 'BEGIN {exit !(a + 0 >= b + 0)}'; }
line() { echo "round trips (sync) vkCreateBuffer $(n "$1" sync_vkCreateBuffer) + async $(n "$1" async_vkCreateBuffer), server creates $(n "$1" buf_creates), render passes $(n "$1" rpasses), submits $(n "$1" submits) per frame"; }
# 1
run none none; rc=$?
base=$(n none sync_vkCreateBuffer)
[ $rc = 0 ] && grep -q '^RESULT ok' "$work/none.res"
step $? "no churn: $(line none); $(cat "$work/none.res")"
# 2
run orphan orphan; rc=$?
extra=$(awk -v a="$(n orphan sync_vkCreateBuffer)" -v b="$base" 'BEGIN {printf "%.1f", a - b}')
[ $rc = 0 ] && grep -q '^RESULT ok' "$work/orphan.res" && le "$extra" 0.5 && ge "$(n orphan buf_creates)" "$(awk -v d="$DRAWS" 'BEGIN {print d * 0.9}')"
step $? "$DRAWS orphans a frame: $(line orphan) (round trips +$extra over step 1; want <= 0.5 with the creates still made); $(cat "$work/orphan.res")"
# 3
run subdata subdata; rc=$?
extra3=$(awk -v a="$(n subdata sync_vkCreateBuffer)" -v b="$base" 'BEGIN {printf "%.1f", a - b}')
[ $rc = 0 ] && grep -q '^RESULT ok' "$work/subdata.res" && le "$extra3" 0.5 && cmp -s "$work/orphan.bin" "$work/subdata.bin"
step $? "$DRAWS busy staging writes a frame: $(line subdata) (round trips +$extra3 over step 1; want <= 0.5; picture $(cmp -s "$work/orphan.bin" "$work/subdata.bin" && echo same as step 2 || echo DIFFERENT)); $(cat "$work/subdata.res")"
kill $VKB_SERVER_PID 2>/dev/null; wait $VKB_SERVER_PID 2>/dev/null; unset VKB_SERVER_PID
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
