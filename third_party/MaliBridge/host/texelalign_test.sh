#!/bin/bash
# Texel buffer views at offsets that are not a multiple of 64 on a driver that wants 64 bytes for storage
# texel buffers (Mali r44+; VKBRIDGE_FAKE_MISSING=texelalign imitates it). The bridge reports single-texel
# alignment (vkd3d-proton 3 refuses the device otherwise) and passes the views on; a player log (Sparking Zero,
# Mali-G1-Ultra r54p1, 8 such views of R32_SFLOAT, range 16/32) showed only 'not 64-byte aligned' without saying
# whether a view was storage (the GPU may read it from the wrong place) or uniform (4 bytes is fine there).
#   1. the server's line names the usage and the client: storage views a warning each, from the view's own
#      usage (VkBufferUsageFlags2CreateInfo, DXVK 3 with maintenance5) or else the buffer's
#   2. uniform views: no warning (legal), one info line; the aligned control view: no line
#   3. every view is made (nothing refused, nothing moved)
# A server of its own (VKB_RUN_DIR); needs out/ built.
cd "$(dirname "$0")"
VKB_RUN_DIR=${VKB_RUN_DIR:-$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/vkbridge-ta-$$.XXXX")}
export VKBRIDGE_SOCKET=$VKB_RUN_DIR/ta.sock VKB_SERVER_LOG=$VKB_RUN_DIR/ta.log
unset VKB_SERVER_PID VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API
. ./server_start.sh
trap 'vkb_server_stop' EXIT
pass=0; fail=0
check() { if eval "$2"; then pass=$((pass+1)); echo "  ok   $1"; else fail=$((fail+1)); echo "  FAIL $1"; fi; }

echo "== imitated texelalign driver"
: >"$VKB_SERVER_LOG"
vkb_server_start VKBRIDGE_FAKE_MISSING=texelalign
timeout 60 ./out/texelalign_check >out/t-ta.log 2>&1
cat out/t-ta.log
check "every view made ($(tail -1 out/t-ta.log))" "grep -q '^OK' out/t-ta.log"
W=$(grep 'texel buffer view' "$VKB_SERVER_LOG")
echo "$W" | sed 's/^/    server: /'
check "storage view at 16: a warning naming 'storage' and the client" \
  "grep -q 'W .*storage texel buffer view at offset 16 (format 100, range 16).*(texelalign_chec pid [0-9]*)' $VKB_SERVER_LOG"
check "storage view at 48: a warning naming 'storage'" "grep -q 'W .*storage texel buffer view at offset 48 (format 100, range 32)' $VKB_SERVER_LOG"
check "no warning for a uniform view (legal at 4 bytes)" "! grep -q 'W .*uniform texel buffer view' $VKB_SERVER_LOG"
check "one info line for the uniform views" "[ \$(grep -c 'I .*uniform texel buffer view at offset' $VKB_SERVER_LOG) = 1 ]"
check "no line for the aligned view at 64" "! grep -q 'texel buffer view at offset 64 ' $VKB_SERVER_LOG"
if grep -q '^view both: SKIP' out/t-ta.log; then
  echo "  (no maintenance5 through the bridge: the view-usage case skipped)"
else
  check "a view's own usage wins over the buffer's (both-usage buffer: its storage view at 48 warned too, its uniform view at 16 not)" \
    "[ \$(grep -c 'W .*storage texel buffer view at offset 48' $VKB_SERVER_LOG) = 2 ]"
  check "the both-usage buffer's uniform view at 16 is not called storage (its own usage crossed the wire)" \
    "[ \$(grep -c 'W .*storage texel buffer view at offset 16' $VKB_SERVER_LOG) = 1 ]"
fi
echo "texelalign_test: $pass passed, $fail failed"
[ "$fail" = 0 ]
