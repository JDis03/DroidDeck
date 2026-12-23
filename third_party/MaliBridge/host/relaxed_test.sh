#!/bin/bash
# VKBRIDGE_STRIP_RELAXED (server_relaxed.c, W3 stacked build lever e): relaxed_unit strips a glslc mediump module (7
# RelaxedPrecision decorations) and the result must still be a valid module (spirv-val, the NDK's, when it is there; a
# missing spirv-val is a FAIL, not a skip). Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
"$out/relaxed_unit" "$work/s.spv"; rc=$?
val=${SPIRV_VAL:-$(command -v spirv-val || ls "$HOME"/Android/Sdk/ndk/*/shader-tools/linux-x86_64/spirv-val 2>/dev/null | head -1)}
[ -n "$val" ] || { echo "FAILED: no spirv-val to check the module"; exit 1; }
"$val" --target-env vulkan1.1 "$work/s.spv"; vrc=$?
echo "spirv-val rc $vrc"
[ $rc = 0 ] && [ $vrc = 0 ] && { echo "OK: stripped and valid"; exit 0; }
echo "FAILED: unit rc $rc, spirv-val rc $vrc"; exit 1
