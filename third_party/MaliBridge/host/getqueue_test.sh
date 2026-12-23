#!/bin/bash
# Huawei Maleoon 910 (a player's server log, build 441, ML-code in the commit): 'CONTAINED driver crash: signal 11
# (address 0x0) in vkGetDeviceQueue on device 18 (steamwebhelper ...)', pc libvulkan.so+0x1da50, right after the
# device was made, on every web helper device of three sessions; each such device was taken as lost. Android's
# loader trampoline writes its dispatch into the queue the driver returned; a driver answering "no such queue"
# (a family/index/flags the device was not made with) returns NULL and the write lands at address 0.
# VKBRIDGE_FAKE_ANDROID_QUEUE=1 imitates that trampoline beneath the desktop loader (which checks for NULL).
#     1  Android's trampoline imitated: a queue the device was not made with (index, family, vkGetDeviceQueue2 index
#        and flags) comes back as none, no contained crash, the device still submits; the server names each ask
#     2  the desktop loader (no imitation): the same, nothing contained
#     3  a device made with up to 2 families x 2 queues (getqueue_check --multi): the server's one line per device has the create infos
#        (family, queueCount, flags, priorities) and the queue families it reported; an ask for an index not made says why
# 4 family 0 x2 made with the protected flag, vkGetDeviceQueue(0, 0) with flags 0 (ANGLE, Steam web helper on the G720 tablet): the queue
#        made at (0, 0), not none (the Gamescope layer asserted on the NULL and the GPU process aborted)
#     6  flags 0 x1 + protected x2 on family 0: vkGetDeviceQueue(0, 1) with flags 0 stays none (the protected queue at index 1 is not a flags-0 queue)
#     7  Maleoon 910's own behaviour (issue #95, XiaoyuZhou000's vkprobe queue): the driver's vkGetDeviceQueue gives NO queue for one made with the
#        protected flag (vkGetDeviceQueue2 works); VKBRIDGE_FAKE_ANDROID_QUEUE=protnull imitates it under Android's trampoline: the guard answers through
#        vkGetDeviceQueue2, the driver's vkGetDeviceQueue is never asked, no contained crash, a queue comes back
#     8  the same imitation with VKBRIDGE_QUEUE_GUARD=0: the player's crash line comes back (the imitation is faithful: step 7 is not green by accident)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
work=$(mktemp -d)
unset VKB_SERVER_PID
export VKBRIDGE_SOCKET=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-getqueue-$$.sock VKB_SERVER_LOG=$work/server.log
trap '[ -n "$VKB_SERVER_PID" ] && kill $VKB_SERVER_PID 2>/dev/null; rm -f "$VKBRIDGE_SOCKET"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1));
  grep -E 'CONTAINED|GetDeviceQueue|LOST|ANDROID_QUEUE' "$VKB_SERVER_LOG" 2>/dev/null | head -8 | cut -c1-260 | sed 's/^/       server: /'; fi; }
srv() {
  [ -n "$VKB_SERVER_PID" ] && kill $VKB_SERVER_PID 2>/dev/null; VKB_SERVER_PID=
  rm -f "$VKB_SERVER_LOG"
  VKB_SERVER_ENV="$*" . ./mali_env.sh >/dev/null
}
logged() { sleep 0.3; grep -c -- "$1" "$VKB_SERVER_LOG"; }
out=${VKB_OUT:-$PWD/out}
CR='CONTAINED driver crash: signal 11 (address .*) in vkGetDeviceQueue' # address 0x0 on Android, (nil) on glibc
NM='a queue this device was not made with'

# 1
srv VKBRIDGE_FAKE_ANDROID_QUEUE=1
r=$(timeout 60 "$out/getqueue_check" 2>&1 | tail -1)
echo "$r" | grep -q '^OK' && [ "$(logged "$CR")" = 0 ] && [ "$(logged "$NM")" -ge 4 ]
step $? "Android's trampoline imitated: $(echo "$r" | cut -c1-120); crashes $(logged "$CR"); named $(logged "$NM")"
[ -n "$KEEP" ] && cp "$VKB_SERVER_LOG" $work/server-1.log

# 2
srv
r=$(timeout 60 "$out/getqueue_check" 2>&1 | tail -1)
echo "$r" | grep -q '^OK' && [ "$(logged "$CR")" = 0 ]
step $? "desktop loader: $(echo "$r" | cut -c1-120); crashes $(logged "$CR"); named $(logged "$NM")"

# 3 the server names what the device was made with and what the physical device told the client, and each ask
srv
r=$(timeout 60 "$out/getqueue_check" --multi 2>&1 | tail -1)
cl=$(grep -c "vkCreateDevice queues on device handle .*: [0-9]* create info(s) {family 0, queueCount [0-9]*, flags 0x0, priorities set}.*the physical device's [0-9]* queue famil.* as reported: {0: flags 0x[0-9a-f]*, queueCount [0-9]*}" "$VKB_SERVER_LOG")
mi=$(grep -c "vkGetDeviceQueue(family 0, index [0-9]*, flags 0x0) on device [0-9]* (handle .*): made with it" "$VKB_SERVER_LOG")
hi=$(grep -c "a queue this device was not made with .*; that family was made with fewer queues (index >= queueCount)" "$VKB_SERVER_LOG")
echo "$r" | grep -q '^OK' && [ "$cl" -ge 1 ] && [ "$hi" -ge 1 ]
step $? "create-info + families line ($cl, want >= 1), the not-made ask with its reason ($hi, want >= 1), made asks said ($mi): $(echo "$r" | cut -c1-100)"
grep -E "vkCreateDevice queues|GetDeviceQueue" "$VKB_SERVER_LOG" | head -4 | cut -c1-420 | sed 's/^/       server: /'

# 4 ANGLE's pair (Steam web helper, G720 tablet): family 0 made with queueCount 2 and the protected flag, vkGetDeviceQueue(0, 0) with flags 0 (Android trampoline imitated: a NULL would be written into)
srv VKBRIDGE_FAKE_ANDROID_QUEUE=1
r=$(timeout 60 "$out/getqueue_check" --protflag 2>&1 | tail -2 | tr '\n' ' ')
echo "$r" | grep -q 'OK:' && [ "$(logged "$CR")" = 0 ]
step $? "made with the protected flag, asked with none: ${r:0:200}"

# 5 spec VUID-VkDeviceCreateInfo-queueFamilyIndex-02802: family 0 made twice, flags 0 x1 and protected x1: v1 (0,0) is the NORMAL queue, v2 with the flag the other
srv
r=$(timeout 60 "$out/getqueue_check" --twoinfo 2>&1 | tail -2 | tr '\n' ' ')
echo "$r" | grep -q 'OK:' && [ "$(logged "$CR")" = 0 ]
step $? "two infos for family 0 (flags 0 + protected): ${r:0:260}"
grep -E "vkCreateDevice queues|vkGetDeviceQueue" "$VKB_SERVER_LOG" | head -3 | cut -c1-400 | sed 's/^/       server: /'

# 6 family 0 made as flags 0 x1 + protected x2: vkGetDeviceQueue(0, 1) has no flags-0 queue at index 1 and must stay none (not the protected one)
srv VKBRIDGE_FAKE_ANDROID_QUEUE=1
r=$(timeout 60 "$out/getqueue_check" --twogap 2>&1 | tail -2 | tr '\n' ' ')
echo "$r" | grep -q 'OK:' && echo "$r" | grep -q 'twogap: .*: none' && [ "$(logged "$CR")" = 0 ]
step $? "flags 0 x1 + protected x2, ask (0, 1) with none: ${r:0:260}"

# 7
srv VKBRIDGE_FAKE_ANDROID_QUEUE=protnull
r=$(timeout 60 "$out/getqueue_check" --protflag 2>&1 | tail -2 | tr '\n' ' ')
echo "$r" | grep -q 'OK:' && echo "$r" | grep -q 'protflag: .*: queue' && [ "$(logged "$CR")" = 0 ] && [ "$(logged 'answered as vkGetDeviceQueue2 with them')" -ge 1 ]
step $? "protected-only queue, driver's vkGetDeviceQueue gives none (Maleoon 910): answered through vkGetDeviceQueue2: ${r:0:200}"

# 8
srv VKBRIDGE_FAKE_ANDROID_QUEUE=protnull VKBRIDGE_QUEUE_GUARD=0
timeout 60 "$out/getqueue_check" --protflag >$work/g0.log 2>&1
sleep 0.5
[ "$(logged "$CR")" -ge 1 ] || grep -q 'Segmentation\|FAILED\|signal 11' $work/g0.log
step $? "the same with the guard off: the crash returns (crashes $(logged "$CR"))"

if [ $fails = 0 ]; then echo "OK: $steps of $steps"; else echo "FAILED: $fails of $steps"; exit 1; fi
