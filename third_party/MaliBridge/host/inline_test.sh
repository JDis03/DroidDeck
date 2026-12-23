#!/bin/bash
# Huawei Maleoon 910 (issue #95, XiaoyuZhou000): the BiSheng compiler (libbishenggpucompiler_v200.so) crashes (SIGSEGV, address 0x4) building a compute
# pipeline whose shader passes a descriptor taken from an array by a runtime index into a function (gamescope's composite.h: sampleLayer(s_samplers[layerIdx], ...)).
# Our own inlining pass (server/spirv_inline.c) takes the call away on Huawei's GPU only (vendor 0x19E5). The host cannot crash BiSheng, so what is shown
# here is the pass and that it costs nothing elsewhere; that BiSheng then builds the pipeline only his device can show.
#     1  the pass alone over tests/inline/desc_fn.spv (functions with a descriptor parameter: one with a loop and a local, one calling another, one with three
#        returns, calls in a selection header and in a loop body): rewritten, no call and no such function left, the others stay, deterministic, a second
#        pass has nothing to do; a module whose functions take no descriptor: untouched
#     2  spirv-val: the original and the rewritten module valid (Vulkan 1.1)
#     3  the picture on lavapipe (VK_DRIVER_FILES): original and rewritten module, 256 floats bit for bit
#     4  the server imitating Maleoon (vendor 0x19E5): the module is rewritten (log), the picture through the bridge is the direct one
#     5  the server imitating Arm's Mali (vendor 0x13B5): NOT rewritten (no log line, the device line has no inlining), the same picture: no change on Mali
#     6  Maleoon with VKBRIDGE_SPIRV_INLINE=0: not rewritten; VKBRIDGE_SPIRV_INLINE=1 on Arm's imitation: rewritten (the switch works both ways)
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-inline-$$.sock log=$work/server.log srv=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
host_icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
val=${SPIRV_VAL:-$(command -v spirv-val || ls "$HOME"/Android/Sdk/ndk/*/shader-tools/linux-x86_64/spirv-val 2>/dev/null | head -1)}
# the SPIR-V the steps read is built here from tests/inline/*.comp (*.spv is git-ignored): glslc --target-env=vulkan1.1, which gives
# the same bytes the test was written against (desc_fn 8208eac7.., no_desc_fn 4d7878df.. with the NDK 27.3 glslc)
glslc_bin=$(command -v glslc || ls "$HOME"/Android/Sdk/ndk/*/shader-tools/linux-x86_64/glslc 2>/dev/null | head -1)
T=$work/spv; mkdir -p "$T"
for s in desc_fn no_desc_fn; do
  [ -n "$glslc_bin" ] && "$glslc_bin" --target-env=vulkan1.1 -o "$T/$s.spv" ../tests/inline/$s.comp 2>"$T/$s.err" || { echo "FAILED: cannot build $s.spv from ../tests/inline/$s.comp (glslc: ${glslc_bin:-none}): $(head -2 "$T/$s.err" 2>/dev/null)"; exit 1; }
done

start() {
  stop
  rm -rf "$sock" "$log" "$cache"; mkdir -p "$cache"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_ERRATA -u VKBRIDGE_MODE -u VKBRIDGE_FAKE_DRIVER_VERSION -u VKBRIDGE_FAKE_DRIVER \
      -u VKBRIDGE_SPIRV_FIX -u VKBRIDGE_SHL_BARRIER -u VKBRIDGE_SPIRV_INLINE -u VKBRIDGE_FAKE_API "$@" \
      VK_DRIVER_FILES=$host_icd VK_ICD_FILENAMES= "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.1; done
}
pic() { # pic <dump>: the picture through the bridge
  VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 120 "$out/inline_picture" $T/desc_fn.spv $T/desc_fn.spv "$1" 2>&1 | tail -1
}

# 1
mkdir -p $work/o
r=$("$out/inline_corpus" $T/desc_fn.spv $T/no_desc_fn.spv $work/o 2>&1 | tail -1)
case $r in OK*) ;; *) "$out/inline_corpus" $T/desc_fn.spv $T/no_desc_fn.spv $work/o 2>&1 | grep -v '^PASS' | head -8 | sed 's/^/       /' ;; esac
[ "${r#OK}" != "$r" ]
step $? "the pass alone: $r"
# 2
if [ -n "$val" ]; then
  $val --target-env vulkan1.1 $T/desc_fn.spv >/dev/null 2>&1 && $val --target-env vulkan1.1 $work/o/desc_fn.inl.spv >$work/val.err 2>&1
  step $? "spirv-val: original and rewritten valid ($(head -2 $work/val.err | tr '\n' ' '))"
else step 1 "spirv-val not found"; fi
# 3
VK_DRIVER_FILES=$host_icd VK_ICD_FILENAMES= timeout 120 "$out/inline_picture" $T/desc_fn.spv $work/o/desc_fn.inl.spv $work/direct.bin >$work/pic.log 2>&1
tail -1 $work/pic.log | grep -q '^OK'
step $? "lavapipe picture, original vs rewritten: $(tail -1 $work/pic.log | cut -c1-120)"
# 4
start VKBRIDGE_FAKE_DRIVER=maleoon
r=$(pic $work/maleoon.bin)
n=$(grep -c "SPIR-V fix: inline: " "$log")
grep -q "descriptor-parameter inlining on" "$log" && [ "$n" -ge 1 ] && echo "$r" | grep -q '^OK' && cmp -s $work/direct.bin $work/maleoon.bin
step $? "Maleoon imitated: rewritten ($n module line(s)), picture through the bridge = direct: $(echo "$r" | cut -c1-60)"
grep -E "SPIR-V fix: inline|inlining" "$log" | head -2 | cut -c1-300 | sed 's/^/       server: /'
# 5
start VKBRIDGE_FAKE_DRIVER=arm
r=$(pic $work/arm.bin)
n=$(grep -c "SPIR-V fix: inline: \|descriptor-parameter inlining" "$log")
[ "$n" = 0 ] && echo "$r" | grep -q '^OK' && cmp -s $work/direct.bin $work/arm.bin
step $? "Arm's Mali imitated: not rewritten ($n inline line(s), want 0), the same picture: $(echo "$r" | cut -c1-60)"
# 6
start VKBRIDGE_FAKE_DRIVER=maleoon VKBRIDGE_SPIRV_INLINE=0
r=$(pic $work/m0.bin); n0=$(grep -c "SPIR-V fix: inline: " "$log")
start VKBRIDGE_FAKE_DRIVER=arm VKBRIDGE_SPIRV_INLINE=1
r1=$(pic $work/a1.bin); n1=$(grep -c "SPIR-V fix: inline: " "$log")
[ "$n0" = 0 ] && [ "$n1" -ge 1 ] && cmp -s $work/direct.bin $work/a1.bin
step $? "VKBRIDGE_SPIRV_INLINE=0 on Maleoon: $n0 module(s) rewritten (want 0); =1 on Arm's imitation: $n1 (want >= 1)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
