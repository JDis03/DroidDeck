#!/bin/bash
# Huawei Maleoon 910 (vendor 0x19E5, Vulkan 1.2.231, no VK_EXT_extended_dynamic_state): Steam's and its web
# helper's first vkCmdBindVertexBuffers2 faulted in the driver, every start (a player's server log, build 441:
# 'CONTAINED driver crash: signal 11 (address 0x0) in vkCmdBindVertexBuffers2 (command 22 of 42 of command
# buffer ...'s replay) on device 6 (steam ...)', fault pc vulkan.hvgr_v200.so+0x305054; same on the web helper).
# The server offers Zink its own extended dynamic state there (emulation; the driver gets none of it) and binds
# through the driver's vkCmdBindVertexBuffers2 whenever vkGetDeviceProcAddr gave one; a driver handing out the
# command for a device without it (imitated: VKBRIDGE_FAKE_GDPA_LEAK) gets it called.
#     1  Maleoon imitated (FAKE_DRIVER=maleoon, Vulkan 1.2, no vidyn/dynrend/eds), leaking driver (faults at 0):
#        Zink's two GL checks right, no contained crash, the server says it does not use the stray command
#     2  the same driver not leaking (NULL for the command): right, nothing to leave out (as before)
#     3  Arm's driver imitated (vendor 0x13B5, Vulkan 1.1, r32p1's gaps), its stray command working: right,
#        and the command is still used (no change off Huawei's driver)
#     4  Maleoon, leaking, VKBRIDGE_DROP_UNOFFERED=0: the player's line comes back (the imitation is faithful)
#     5  Maleoon 920 imitated (Vulkan 1.3: its own vkCmdBindVertexBuffers2 is core): kept, nothing left out
#     6  Maleoon at Vulkan 1.2 whose driver HAS VK_EXT_extended_dynamic_state (enabled on the device), its command
#        working: kept, nothing left out
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
work=$(mktemp -d)
unset VKB_SERVER_PID
export VKBRIDGE_SOCKET=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-maleoonvb-$$.sock VKB_SERVER_LOG=$work/server.log
trap '[ -n "$VKB_SERVER_PID" ] && kill $VKB_SERVER_PID 2>/dev/null; rm -f "$VKBRIDGE_SOCKET"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1));
  grep -E 'CONTAINED|BindVertexBuffers2|LOST|GPU:|promotion: .* stays|imitating' "$VKB_SERVER_LOG" 2>/dev/null | head -8 | cut -c1-260 | sed 's/^/       server: /'; fi; }
zink() { MESA_LOADER_DRIVER_OVERRIDE=zink GALLIUM_DRIVER=zink timeout 120 "$@"; }
srv() { # srv <api> <server env...>
  local api=$1; shift
  [ -n "$VKB_SERVER_PID" ] && kill $VKB_SERVER_PID 2>/dev/null; VKB_SERVER_PID=
  rm -f "$VKB_SERVER_LOG"
  VKB_MISSING_ADD=${MISS-vidyn,dynrend,eds} VKB_SERVER_ENV="${api:+VKBRIDGE_FAKE_API=$api} $*" . ./mali_env.sh >/dev/null
  export VKBRIDGE_MAX_API=${api:-1.3}
  export VKBRIDGE_HIDE_EXTS=$VKBRIDGE_HIDE_EXTS,VK_EXT_graphics_pipeline_library,VK_EXT_extended_dynamic_state3
}
gl() { zink python3 -I ../tests/gl/$1 >$work/$1.log 2>&1; grep -o 'RESULT.*' $work/$1.log | tail -1; }
logged() { sleep 0.3; grep -c -- "$1" "$VKB_SERVER_LOG"; }
CR='CONTAINED driver crash: signal 11 (address .*) in vkCmdBindVertexBuffers2' # address 0x0 on Android, (nil) on glibc
NU='vkCmdBindVertexBuffers2 from the driver for a device without it: not used'
KE='vkCmdBindVertexBuffers2 from the driver for a device without it: kept'
# Zink's binds without GL (tests/vb2_check.c: a client named "mesa zink"; the host's Zink refuses a CPU device);
# with VKB_GL=1 also Zink itself (glvtxlayout.py, gleds.py) where the host's Zink runs
out=${VKB_OUT:-$PWD/out}
both() {
  r0=$(timeout 60 "$out/vb2_check" 2>&1 | tail -1); r1=ok; r2=ok
  [ -n "$VKB_GL" ] && { r1=$(gl glvtxlayout.py); r2=$(gl gleds.py); }
  echo "$r0" | grep -q "^OK" && { [ -z "$VKB_GL" ] || { echo "$r1" | grep -q "^RESULT ok" && echo "$r2" | grep -q "^RESULT ok"; }; }
}
say() { echo "vb2_check $(echo "$r0" | cut -c1-110); vtxlayout $(echo "$r1" | cut -c1-24); gleds $(echo "$r2" | cut -c1-24); crashes $(logged "$CR"); not used $(logged "$NU"); kept $(logged "$KE")"
  [ -n "$r1" ] || [ -z "$VKB_GL" ] || echo "       (no RESULT: $(tail -c 400 $work/glvtxlayout.py.log 2>/dev/null | tr '\n' ' '); server: $(grep -m2 -E ' E |FATAL|cannot' "$VKB_SERVER_LOG" 2>/dev/null | cut -c1-200 | tr '\n' ' '))"; }

# 1
srv 1.2 VKBRIDGE_FAKE_DRIVER=maleoon VKBRIDGE_FAKE_GDPA_LEAK=crash
both && [ "$(logged "$CR")" = 0 ] && [ "$(logged "$NU")" -ge 1 ] && [ "$(logged 'extended dynamic state 1 and 2 for Zink: emulated')" -ge 1 ]
step $? "maleoon, leaking driver: $(say)"
[ -n "$KEEP" ] && cp "$VKB_SERVER_LOG" $work/server-1.log

# 2
srv 1.2 VKBRIDGE_FAKE_DRIVER=maleoon
both && [ "$(logged "$CR")" = 0 ] && [ "$(logged "$NU")" = 0 ]
step $? "maleoon, driver not leaking: $(say)"

# 3
srv 1.1 VKBRIDGE_FAKE_DRIVER=arm VKBRIDGE_FAKE_GDPA_LEAK=works
both && [ "$(logged "$CR")" = 0 ] && [ "$(logged "$NU")" = 0 ]
step $? "arm r32p1-like, stray command that works: still used: $(say)"

# 4
srv 1.2 VKBRIDGE_FAKE_DRIVER=maleoon VKBRIDGE_FAKE_GDPA_LEAK=crash VKBRIDGE_DROP_UNOFFERED=0
both
[ "$(logged "$CR")" -ge 1 ]
step $? "maleoon, leaking, VKBRIDGE_DROP_UNOFFERED=0: the player's line: $(grep -m1 -o "$CR[^-]*" "$VKB_SERVER_LOG" | cut -c1-120)"

# 5
srv "" VKBRIDGE_FAKE_DRIVER=maleoon
both && [ "$(logged "$CR")" = 0 ] && [ "$(logged "$NU")" = 0 ]
step $? "maleoon 920-like at Vulkan 1.3 (core command): not left out: $(say)"

# 6
MISS=vidyn,dynrend srv 1.2 VKBRIDGE_FAKE_DRIVER=maleoon VKBRIDGE_FAKE_GDPA_LEAK=works
both && [ "$(logged "$CR")" = 0 ] && [ "$(logged "$NU")" = 0 ]
step $? "maleoon at 1.2 with the driver's own extended dynamic state: not left out: $(say)"

if [ $fails = 0 ]; then echo "OK: $steps of $steps"; else echo "FAILED: $fails of $steps"; exit 1; fi
