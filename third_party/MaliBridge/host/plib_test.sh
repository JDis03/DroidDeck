#!/bin/bash
# VK_KHR_pipeline_library on a driver without it (Mali r44p1/r49p1: neither it nor
# VK_EXT_graphics_pipeline_library). DXVK >= 2.7 (v2.7.1, proton-cachyos 10.0: dxvk_device_info.cpp:878)
# lists VK_KHR_pipeline_library as REQUIRED (the dependency of its optional graphics pipeline library) and
# says "Skipping: Device does not support required feature 'khrPipelineLibrary'" -> "No adapters found".
# The bridge offers the extension as a stub there (client/emu.c), takes it out of the driver's
# vkCreateDevice list (server_instance.c), and refuses what only the extension's users could do - a
# pipeline made with LIBRARY_BIT or from libraries (server_plib.c) - with VK_ERROR_FEATURE_NOT_PRESENT.
# VK_EXT_graphics_pipeline_library stays unoffered (DXVK then makes monolithic pipelines, as before).
#   1  the driver imitated without it (VKBRIDGE_FAKE_MISSING=VK_KHR_pipeline_library, also under the suite's
#      Mali profile): the client lists it (spec 1), not VK_EXT_graphics_pipeline_library; plib_check's
#      device (as DXVK 2.7.1 makes it) is made; the server says once that the bridge offers it
#   2  the same, a pipeline with LIBRARY_BIT in the flags: -8, no handle
#   3  the same, a VkPipelineLibraryCreateInfoKHR naming a library: -8, no handle
#   4  the same, LIBRARY_BIT in VkPipelineCreateFlags2CreateInfo: -8, no handle
#   5  the desktop driver as it is (it has the extension): listed, the device made, the server's line absent
# A server of its own (VKB_RUN_DIR); needs out/ built.
cd "$(dirname "$0")"
VKB_RUN_DIR=${VKB_RUN_DIR:-$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pl-$$.XXXX")}
export VKBRIDGE_SOCKET=$VKB_RUN_DIR/pl.sock VKB_SERVER_LOG=$VKB_RUN_DIR/pl.log
unset VKB_SERVER_PID VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API
. ./server_start.sh
trap 'vkb_server_stop' EXIT
pass=0; fail=0
check() { if eval "$2"; then pass=$((pass+1)); echo "  ok   $1"; else fail=$((fail+1)); echo "  FAIL $1"; fi; }
LINE="VK_KHR_pipeline_library offered by the bridge (the driver has none): no pipeline libraries without VK_EXT_graphics_pipeline_library; DXVK >= 2.7 requires the extension"
# run <log> [mode]: plib_check through the bridge (the client hides nothing of its own)
run() { VKBRIDGE_HIDE_EXTS= VKBRIDGE_MAX_API= timeout 60 ./out/plib_check "${@:2}" >"$1" 2>&1; }

echo "== 1. the driver imitated without it"
: >"$VKB_SERVER_LOG"
vkb_server_start VKBRIDGE_FAKE_MISSING=VK_KHR_pipeline_library
run out/t-pl-1.log
check "listed with spec 1, no VK_EXT_graphics_pipeline_library ($(grep -m2 '^listed\|^gpl' out/t-pl-1.log | tr '\n' ' '))" \
  "grep -q '^listed: 1 spec=1' out/t-pl-1.log && grep -q '^gpl: 0' out/t-pl-1.log"
check "the device DXVK 2.7.1 asks for is made ($(grep -m1 '^device' out/t-pl-1.log))" "grep -q '^device: 0' out/t-pl-1.log"
sleep 0.3
check "the server's one line" "[ \$(grep -cF '$LINE' $VKB_SERVER_LOG) = 1 ]"

echo "== 2-4. what only the extension's users could do"
for m in libbit libinfo flags2; do
  : >"$VKB_SERVER_LOG"
  run out/t-pl-$m.log $m
  check "$m: refused -8, no handle ($(grep -m1 "^$m" out/t-pl-$m.log); $(grep -m1 '^handle' out/t-pl-$m.log))" \
    "grep -q '^$m: -8' out/t-pl-$m.log && grep -q '^handle: 0' out/t-pl-$m.log"
  sleep 0.3
  check "$m: the server says why, once" "[ \$(grep -c 'VK_KHR_pipeline_library: .*refused' $VKB_SERVER_LOG) = 1 ]"
done

echo "== 5. the desktop driver as it is"
: >"$VKB_SERVER_LOG"
vkb_server_start LD_PRELOAD=
LD_PRELOAD= run out/t-pl-5.log
if grep -q '^listed: 1' out/t-pl-5.log; then
  check "listed, the device is made ($(grep -m1 '^device' out/t-pl-5.log))" "grep -q '^device: 0' out/t-pl-5.log"
  sleep 0.3
  check "no stub line" "! grep -qF '$LINE' $VKB_SERVER_LOG"
else
  echo "  skip the desktop driver has no VK_KHR_pipeline_library"
fi

echo "plib_test: $pass passed, $fail failed"
[ "$fail" = 0 ]
