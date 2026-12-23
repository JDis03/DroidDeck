#!/bin/bash
# A driver that loses its flags-0 queue on a device made with protectedMemory turned on (a Maleoon 910 server log: Steam's
# web helper faulted at address 0 in vkGetDeviceQueue right after its device was made; Android's loader trampoline
# writes into the NULL queue the driver gave back). The bridge reports protectedMemory false (in
# VkPhysicalDeviceProtectedMemoryFeatures and VkPhysicalDeviceVulkan11Features) and takes it off a device request that
# turns it on anyway, so the driver never sees it. VKBRIDGE_FAKE_ANDROID_QUEUE=protfeat imitates that driver (it
# reports protectedMemory, and its vkGetDeviceQueue gives NULL on a device made with it) under Android's trampoline.
#   1  imitated, protectedMemory turned on in VkPhysicalDeviceProtectedMemoryFeatures: reported false in both structures,
#      taken off at vkCreateDevice (the server's line), no contained crash, the queue submits
#   2  the same with protectedMemory in VkPhysicalDeviceVulkan11Features
#   3  imitated, VKBRIDGE_PROTECTED_MEMORY=1 (reported and passed as the driver has it): the crash comes back (the imitation is
#      faithful: steps 1-2 are not green by accident)
#   4  the desktop driver as it is (no imitation): reported false, a request with it is still made, the queue submits
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
work=$(mktemp -d)
unset VKB_SERVER_PID
export VKBRIDGE_SOCKET=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-protmem-$$.sock VKB_SERVER_LOG=$work/server.log
trap '[ -n "$VKB_SERVER_PID" ] && kill $VKB_SERVER_PID 2>/dev/null; rm -f "$VKBRIDGE_SOCKET"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1));
  grep -E 'CONTAINED|GetDeviceQueue|protectedMemory|LOST|ANDROID_QUEUE' "$VKB_SERVER_LOG" 2>/dev/null | head -8 | cut -c1-260 | sed 's/^/       server: /'; fi; }
srv() {
  [ -n "$VKB_SERVER_PID" ] && kill $VKB_SERVER_PID 2>/dev/null; VKB_SERVER_PID=
  rm -f "$VKB_SERVER_LOG"
  VKB_SERVER_ENV="$*" . ./mali_env.sh >/dev/null
}
logged() { sleep 0.3; grep -c -- "$1" "$VKB_SERVER_LOG"; }
out=${VKB_OUT:-$PWD/out}
CR='CONTAINED driver crash: signal 11 (address .*) in vkGetDeviceQueue'
OFF='protectedMemory.*taken off'

for n in 1 2; do
  mode=--protfeat; [ $n = 2 ] && mode=--protfeat11
  srv VKBRIDGE_FAKE_ANDROID_QUEUE=protfeat
  timeout 60 "$out/getqueue_check" $mode >$work/c$n.log 2>&1
  rep=$(grep -m1 '^reported' $work/c$n.log)
  r=$(tail -1 $work/c$n.log)
  echo "$rep" | grep -q 'protectedMemory 0 (ProtectedMemoryFeatures), 0 (Vulkan11Features)' && echo "$r" | grep -q '^OK' &&
    [ "$(logged "$CR")" = 0 ] && [ "$(logged "$OFF")" -ge 1 ]
  step $? "$n imitated, $mode: ${rep:-no report}; $(echo "$r" | cut -c1-100); crashes $(logged "$CR"); taken off $(logged "$OFF")"
done

# 3
srv VKBRIDGE_FAKE_ANDROID_QUEUE=protfeat VKBRIDGE_PROTECTED_MEMORY=1
timeout 60 "$out/getqueue_check" --protfeat >$work/c3.log 2>&1
sleep 0.5
[ "$(logged "$CR")" -ge 1 ] || grep -q 'Segmentation\|FAILED\|signal 11' $work/c3.log
step $? "3 imitated, VKBRIDGE_PROTECTED_MEMORY=1: the crash comes back (crashes $(logged "$CR"); $(grep -m1 '^reported' $work/c3.log); $(tail -1 $work/c3.log | cut -c1-80))"

# 4
srv
timeout 60 "$out/getqueue_check" --protfeat >$work/c4.log 2>&1
rep=$(grep -m1 '^reported' $work/c4.log)
r=$(tail -1 $work/c4.log)
echo "$rep" | grep -q 'protectedMemory 0 (ProtectedMemoryFeatures), 0 (Vulkan11Features)' && echo "$r" | grep -q '^OK' && [ "$(logged "$CR")" = 0 ]
step $? "4 desktop driver, --protfeat: ${rep:-no report}; $(echo "$r" | cut -c1-100)"

if [ $fails = 0 ]; then echo "OK: protmem $steps steps"; else echo "FAILED: protmem $fails of $steps"; exit 1; fi
