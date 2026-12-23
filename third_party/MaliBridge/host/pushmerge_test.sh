#!/bin/bash
# Emulated push descriptors keep the bindings a push does not name (server_emu_push.c). Vulkan: a
# vkCmdPushDescriptorSetKHR updates only the bindings it names; the others keep what was pushed before.
# The emulation (drivers without VK_KHR_push_descriptor, Mali-G720 r44p1) built every set from that one
# push's writes, so after a partial push the other bindings were undefined (SPILL 11-25: vkd3d pushes root
# descriptors partially when its root CBVs are push descriptors).
#   1  native push descriptors (the desktop driver's own): smoke's push check passes, partial passes included
#      (the check itself is right);
#   2  push descriptors taken as missing (VKBRIDGE_FAKE_MISSING=push, the emulation): the same check passes -
#      whole pushes, a partial push by writes and a partial push by a one-entry template;
#   3  the emulation was in use in 2 (server log: emulating, push in the missing list).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-pushmerge-$$.sock
log=$work/server.log
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -rf "$cache" "$sock"; mkdir -p "$cache"; : > "$log"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_EMULATE -u VKBRIDGE_MODE "$@" \
      VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
smoke() { VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/vkbridge-smoke" > "$work/smoke-$1.log" 2>&1; grep -m1 'push descriptors' "$work/smoke-$1.log"; }

start
l=$(smoke native); stop
grep -q '^PASS push descriptors: .*partial' "$work/smoke-native.log"
step $? "native push descriptors: ${l:-no push line}"

start VKBRIDGE_FAKE_MISSING=push
l=$(smoke emu); stop
grep -q '^PASS push descriptors: .*partial' "$work/smoke-emu.log"
step $? "emulated push descriptors: ${l:-no push line (smoke died?)}"

e=$(grep -o 'emulating 0x[0-9a-f]*' "$log" | head -1 | sed 's/emulating //')
[ -n "$e" ] && [ $(( e & (1 << 14) )) != 0 ]
step $? "emulation in use: emulating ${e:-none} (VKB_EMU_PUSH_DESC = 1<<14)"

if [ $fails = 0 ]; then echo "OK: $steps of $steps"; else echo "FAILED: $fails of $steps"; KEEP=1; echo "logs: $work"; fi
[ $fails = 0 ]
