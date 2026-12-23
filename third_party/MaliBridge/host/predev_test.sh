#!/bin/bash
# The physical-device queries before the first vkCreateDevice (client/predev.c), on the desktop driver with a
# server of its own. predev_check probes the GPU like a launcher (features2 / properties2 chains, queue families,
# every ASTC format twice, a refused image format 30 times, external properties) and leaves:
#   1  without a device: the client's stderr has one "predev: exited before vkCreateDevice after N queries (...)"
#      line with the call counts and "last:" (and "first refusal:" when the check saw one), the counts matching
#      the check's own (formats with no features, refused image formats)
#   2  with a device: no such line
#   3  VKBRIDGE_PREDEV_TRACE=1: a line per query before the device (the pNext sTypes of the chains, the queue
#      families, the external queries), the refused queries the first and every 25th, "vkCreateDevice reached"
#   4  VKBRIDGE_LOG_LEVEL=-1: nothing written at all
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-predev-$$.sock
srv=
rm -f "$sock"
env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_ERRATA_IMITATE -u VKBRIDGE_MODE \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$cache" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_LOG_LEVEL VKBRIDGE_PREDEV_TRACE
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; sed 's/^/         /' "$work/err" | head -8; fails=$((fails+1)); fi; }
# run <env...> -- <args>: the check's stdout in $work/out, its stderr in $work/err
run() {
  local e=()
  while [ "$1" != -- ]; do e+=("$1"); shift; done
  shift
  env "${e[@]}" timeout 60 "$out/predev_check" "$@" >"$work/out" 2>"$work/err"
  rc=$?
}
counts() { sed -n 's/^COUNTS //p' "$work/out"; }

# 1
run -- ; line=$(grep 'predev: exited before vkCreateDevice' "$work/err")
zero=$(counts | sed 's/.*zero_feature=\([0-9]*\).*/\1/'); ref=$(counts | sed 's/.*refused_image=\([0-9]*\).*/\1/')
ok=1
[ $rc = 0 ] && [ "$(echo "$line" | grep -c .)" = 1 ] || ok=0
echo "$line" | grep -Eq 'after [0-9]+ queries \(enumerate [0-9]+, features [0-9]+, properties [0-9]+, queue families [0-9]+, format [0-9]+' || ok=0
echo "$line" | grep -q 'external 3' || ok=0
echo "$line" | grep -Eq '; last: vkGetPhysicalDeviceExternalBufferProperties' || ok=0
if [ "${ref:-0}" -gt 0 ]; then echo "$line" | grep -q "image format 30 ($ref refused)" || ok=0; echo "$line" | grep -q 'first refusal: vkGetPhysicalDeviceImageFormatProperties2\|first refusal: vkGetPhysicalDeviceFormatProperties' || ok=0; fi
if [ "${zero:-0}" -gt 0 ]; then echo "$line" | grep -q "format [0-9]* ($zero with no features)" || ok=0; fi
[ $ok = 1 ]; step $? "no device: $(echo "$line" | sed 's/^.*predev: //' | cut -c1-230) [check: zero_feature=$zero refused_image=$ref]"
# 2
run -- device; [ $rc = 0 ] && grep -q '^PASS vkCreateDevice' "$work/out" && ! grep -q 'predev:' "$work/err"
step $? "a device is made: no predev line"
# 3
run VKBRIDGE_PREDEV_TRACE=1 -- ; ok=1
for pat in 'predev: #[0-9]* vkEnumeratePhysicalDevices' 'predev: #[0-9]* vkGetPhysicalDeviceFeatures2 pNext sTypes 1000286000 51' \
           'predev: #[0-9]* vkGetPhysicalDeviceProperties2 pNext sTypes 1000196000' 'predev: #[0-9]* vkGetPhysicalDeviceQueueFamilyProperties' \
           'predev: #[0-9]* vkGetPhysicalDeviceExternalSemaphoreProperties handle 0x' 'predev: #[0-9]* vkGetPhysicalDeviceExternalFenceProperties handle 0x' \
           'predev: #[0-9]* vkGetPhysicalDeviceExternalBufferProperties handle 0x'; do
  grep -q -- "$pat" "$work/err" || { ok=0; echo "         missing: $pat"; }
done
if [ "${ref:-0}" -ge 26 ]; then
  [ "$(grep -c 'vkGetPhysicalDeviceImageFormatProperties2 .* refused (' "$work/err")" = 2 ] || { ok=0; echo "         refused image lines: not 2 (the 1st and the 25th of $ref)"; }
fi
if [ "${zero:-0}" -ge 26 ]; then
  [ "$(grep -c 'vkGetPhysicalDeviceFormatProperties .* refused (' "$work/err")" = 3 ] || { ok=0; echo "         empty format lines: not 3 (1st, 25th, 50th of $zero)"; }
fi
grep -q 'predev: exited before vkCreateDevice' "$work/err" || ok=0
[ $ok = 1 ]; step $? "VKBRIDGE_PREDEV_TRACE=1: a line per query, refusals 1st/every 25th ($(grep -c 'predev: #' "$work/err") lines)"
# 3b: trace with a device says where it was reached and stops
run VKBRIDGE_PREDEV_TRACE=1 -- device; grep -q 'predev: #[0-9]* vkCreateDevice reached after [0-9]* queries' "$work/err" && ! grep -q 'exited before vkCreateDevice' "$work/err"
step $? "trace with a device: 'vkCreateDevice reached', no exit line"
# 4
run VKBRIDGE_LOG_LEVEL=-1 VKBRIDGE_PREDEV_TRACE=1 -- ; ! grep -q 'predev:' "$work/err"
step $? "VKBRIDGE_LOG_LEVEL=-1: silent"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; [ -n "$KEEP" ] && echo "kept $work"; exit 1; fi
