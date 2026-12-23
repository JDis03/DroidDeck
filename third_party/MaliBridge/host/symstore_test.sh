#!/bin/bash
# Player crash frames name our server by offset only ('crash-frame #07 pc 0x...3af3b0 libvkbridge_server.so (BuildId: none)'):
# the release binary is stripped, has no build id, and a later rebuild of the same commit does not match it (v0.5.6: .text
# 1,473,904 bytes in the APK, 1,502,816 rebuilt), so no frame of a player log could be named. scripts/build-server-android.sh
# now links a GNU build id into both outputs and keeps an unstripped copy of each in a symbol store keyed by it
# (VKB_SYMBOL_STORE, index.tsv: build id, file, git describe, path); tools/vkb-symbolize.py names
# 'libvkbridge_server.so+0x...' / 'pc 0x... libvkbridge_server.so (BuildId: ...)' from a player log by that id (or by the
# git describe of the server log's 'Build v...' line when the id is not in the log).
#   1  both stripped outputs carry a GNU build id (what a player's crash line can print)
#   2  the store holds the unstripped copies under those ids, the index names them with the git describe
#   3  a crash-frame line with the build id: the offset of a known function (+0x10) is named
#   4  the '+0x' form with --describe (a log whose build id was redacted or 'none') names it too
#   5  an unknown build id: says so, names nothing
# Needs the NDK (VKB_NDK or ~/Android/Sdk/ndk/*); prints SKIP without it. Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")/.."
root=$PWD
ndk=${VKB_NDK:-$(ls -d "$HOME"/Android/Sdk/ndk/* 2>/dev/null | sort -V | tail -1)}
[ -d "$ndk" ] || { echo "SKIP: no NDK"; exit 0; }
bin=$(ls -d "$ndk"/toolchains/llvm/prebuilt/*/bin | head -1)
work=$(mktemp -d)
trap '[ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
bid() { "$bin/llvm-readelf" -n "$1" 2>/dev/null | awk '/Build ID:/ {print $3; exit}'; }

VKB_SYMBOL_STORE=$work/store scripts/build-server-android.sh "$ndk" "$work/jni" >"$work/build.log" 2>&1
r=$?
s=$work/jni/arm64-v8a/libvkbridge_server.so j=$work/jni/arm64-v8a/libvkbridge_jni.so
sid=$(bid "$s"); jid=$(bid "$j")
[ $r = 0 ] && [ -n "$sid" ] && [ -n "$jid" ] && [ "$sid" != "$jid" ]
step $? "1 build rc $r; build ids: server ${sid:-none}, jni ${jid:-none}"
desc=$(git describe --tags --match 'v[0-9]*' --always --dirty 2>/dev/null)
us=$work/store/$sid/libvkbridge_server.so
[ -n "$sid" ] && [ -f "$us" ] && [ "$(bid "$us")" = "$sid" ] && "$bin/llvm-nm" "$us" 2>/dev/null | grep -q " device_cleanup$" &&
  grep -q "^$sid	libvkbridge_server.so	$desc	" "$work/store/index.tsv" && grep -q "^$jid	libvkbridge_jni.so	$desc	" "$work/store/index.tsv"
step $? "2 store: $(wc -l < "$work/store/index.tsv" 2>/dev/null || echo 0) index line(s), unstripped server $( [ -f "$us" ] && echo kept || echo missing)"
addr=$("$bin/llvm-nm" "$us" 2>/dev/null | awk '$3 == "device_cleanup" {print $1; exit}')
off=$(printf '0x%x' $((0x${addr:-0} + 0x10)))
line="vkbridge-server E crash-frame #07 pc 0x$(printf '%016x' $((off))) libvkbridge_server.so (BuildId: $sid) via=unwind"
out3=$(echo "$line" | VKB_SYMBOL_STORE=$work/store python3 -I tools/vkb-symbolize.py 2>&1)
echo "$out3" | grep -q "device_cleanup+0x10"
step $? "3 crash-frame line by build id: $(echo "$out3" | tail -1 | cut -c1-140)"
out4=$(echo "  called from: libvkbridge_server.so+${off#0x} <- libc.so+0x1234" | sed "s/+/+0x/" | VKB_SYMBOL_STORE=$work/store python3 -I tools/vkb-symbolize.py --describe "$desc" 2>&1)
echo "$out4" | grep -q "device_cleanup+0x10"
step $? "4 '+0x' form by describe: $(echo "$out4" | tail -1 | cut -c1-140)"
out5=$(echo "crash-frame #00 pc 0x0000000000001000 libvkbridge_server.so (BuildId: 0123456789abcdef0123456789abcdef01234567)" | VKB_SYMBOL_STORE=$work/store python3 -I tools/vkb-symbolize.py 2>&1)
echo "$out5" | grep -q "not in the symbol store" && ! echo "$out5" | grep -q "device_cleanup"
step $? "5 unknown build id: $(echo "$out5" | tail -1 | cut -c1-120)"
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; fi
[ $fails = 0 ]
