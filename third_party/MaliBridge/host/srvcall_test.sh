#!/bin/bash
# SRVCALL (server_srvcall.c): the cheaper per-command paths give the driver the same commands, and cost less.
# tests/srvcall_bench (a DXVK-shaped frame: 1500 draws, 72 passes, 6 command buffers, 600 pipelines, 300 sets a frame) through
# a server imitating the G925 r49p1 as Dark Souls III sees it (its emulations: BC, divisor, robustness2, clip/cull, ...; its errata),
# once with VKBRIDGE_SRVCALL=0 (every path as before) and once by default, each server with tests/cmdhash_layer.c on its driver.
# FAIL when the hashes of the driver's commands differ (or are empty); the server's CPU per frame for both is printed (pairs of
# interleaved runs, SRVCALL_PAIRS, default 2). SRVCALL_FRAMES (default 1500) frames a run after 30 warm-up frames.
cd "$(dirname "$0")"
frames=${SRVCALL_FRAMES:-1500}; pairs=${SRVCALL_PAIRS:-2}
VKB_RUN_DIR=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkbridge-srvcall-$$.XXXX")
export VKBRIDGE_SOCKET=$VKB_RUN_DIR/server.sock
unset VKBRIDGE_CACHE_DIR VKB_SERVER_PID
. ./server_start.sh
trap 'vkb_server_stop; rm -rf "$VKB_RUN_DIR"' EXIT
miss=bc,clip,cull,divisor,robustness2,fillmode,multiviewport,desclimits,opaquefd,lazymem,dmabuflinear,planarext
fail=0
declare -A H CPU
for p in $(seq "$pairs"); do
  for arm in off on; do
    sw=; [ $arm = off ] && sw=VKBRIDGE_SRVCALL=0
    export VKB_SERVER_LOG=$VKB_RUN_DIR/server-$arm-$p.log
    rm -f "$VKB_RUN_DIR/hash-$arm"
    vkb_server_start $sw VKBRIDGE_CACHE_DIR=$VKB_RUN_DIR/cache-$arm-$p VKBRIDGE_FAKE_MISSING=$miss vk_require_etc2=true vk_require_astc=true \
      VKBRIDGE_FAKE_DRIVER_VERSION=r49p1:csf VK_LAYER_PATH=$PWD/out/cmdhash VK_INSTANCE_LAYERS=VK_LAYER_VKB_cmdhash CMDHASH_OUT=$VKB_RUN_DIR/hash-$arm
    line=$(VKBRIDGE_HIDE_EXTS=VK_EXT_vertex_attribute_divisor,VK_KHR_vertex_attribute_divisor VKBRIDGE_MAX_API=1.3 \
           timeout 600 ./out/srvcall_bench "$frames" 2>/dev/null | grep '^bench:')
    sleep 0.3
    h=$(cat "$VKB_RUN_DIR/hash-$arm" 2>/dev/null)
    said=$(grep -c "server per-call fast paths $([ $arm = off ] && echo off || echo on)" "$VKB_SERVER_LOG")
    cpu=$(echo "$line" | sed -n 's/.*server cpu \([0-9.]*\) ms.*/\1/p')
    echo "pair $p $arm: server cpu ${cpu:-?} ms/frame; driver commands: ${h:-none}; switch line seen: $said"
    [ -n "$line" ] && [ "$said" -ge 1 ] || { echo "FAIL $arm run $p: no bench line or no switch line"; fail=1; }
    [ $p = 1 ] && H[$arm]=$h
    CPU[$arm]="${CPU[$arm]} $cpu"
    vkb_server_stop
  done
done
case "${H[on]}" in cmds=0*|"") echo "FAIL: no driver commands hashed"; fail=1;; esac
if [ "${H[on]}" != "${H[off]}" ]; then echo "FAIL: the driver got different commands (off: ${H[off]} / on: ${H[on]})"; fail=1
else echo "PASS same driver commands both ways (${H[on]})"; fi
echo "server cpu ms/frame: off${CPU[off]} | on${CPU[on]}"
[ $fail = 0 ] && echo "srvcall_test: OK" || echo "srvcall_test: FAILED"
exit $fail
