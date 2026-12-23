#!/bin/bash
# Player logs (Xiaomi XRing O3, Mali-G2-Ultra-NX MC16; two players' server logs): the one server died 'with signal 6 ... in vkCmdBeginRendering from steamwebhelper ... (libc.so+0x7be10)',
# its frames libc x9 under libGLES_mali.so, heap 2.3-2.5 GB, and nothing said WHY libc aborted (crash.log: nothing of the app's).
# bionic keeps the abort's words in a mapping named "abort message"; the crash line now quotes them (server_crashctx.c).
# VKBRIDGE_TEST_CRASH_CMD=vkBindImageMemory VKBRIDGE_TEST_CRASH_ABORT=<text>: the client's bind aborts after leaving <text> as bionic does.
#   1  the crash line says signal 6 and 'abort message: "<text>"' (a Scudo-style heap error text);
#   2  VKBRIDGE_TEST_CRASH_ABORT=-: abort() without a message -> 'abort message: none (...)';
#   3  a segfault (no abort) has no 'abort message' line.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
srv=
trap '[ -n "$srv" ] && kill $srv 2>/dev/null; rm -f "$work"/*.sock; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() {
  local name=$1 ab=$2 sock=$work/$1.sock
  env VKBRIDGE_NO_CRASH_GUARD=1 VKBRIDGE_PROBE=0 VKBRIDGE_TEST_CRASH_CMD=vkBindImageMemory VKBRIDGE_TEST_CRASH_ABORT="$ab" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$work/$name.log" --cache-dir "$work/c-$name" >/dev/null 2>"$work/$name.err" &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 60 "$out/vkbridge-smoke" >"$work/$name.smoke" 2>&1
  for _ in $(seq 50); do kill -0 $srv 2>/dev/null || break; sleep 0.1; done
  kill $srv 2>/dev/null; wait $srv 2>/dev/null; srv=
}
msg='Scudo ERROR: corrupted chunk header at address 0x200007a0b2c4f30'
run abort "$msg"
line=$(grep -m1 'crashed with signal' "$work/abort.log" | sed 's/.*vkbridge-server E //')
am=$(grep -m1 'abort message:' "$work/abort.log" | sed 's/.*vkbridge-server E *//')
echo "$line" | grep -q '^crashed with signal 6 .* in vkBindImageMemory' && [ "$am" = "abort message: \"$msg\"" ]
step $? "1 the abort's words are quoted: ${line:0:90} | ${am:-no line}"
run none -
am=$(grep -m1 'abort message:' "$work/none.log" | sed 's/.*vkbridge-server E *//')
grep -q 'crashed with signal 6' "$work/none.log" && echo "$am" | grep -q '^abort message: none'
step $? "2 abort() without a message: ${am:-no line}"
run segv ""
grep -q 'crashed with signal 11' "$work/segv.log" && ! grep -q 'abort message' "$work/segv.log"
step $? "3 a segfault has no abort line ($(grep -c 'abort message' "$work/segv.log"))"
[ $fails = 0 ] && echo "OK: abortmsg_test $steps steps" || echo "FAILED: abortmsg_test $fails of $steps"
[ $fails = 0 ]
