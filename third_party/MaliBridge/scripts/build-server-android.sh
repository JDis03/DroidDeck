#!/bin/bash
# Builds the bridge server for the device (bionic, arm64-v8a, API 26) with the NDK's clang:
#   scripts/build-server-android.sh <ndk-dir> <jniLibs-out-dir>
# Two outputs under <jniLibs-out-dir>/arm64-v8a:
#   libvkbridge_server.so  a standalone executable, named like a library so that Android extracts
#                          it into the native library directory, the one place an app may exec from
#   libvkbridge_jni.so     the same server as a JNI library the app loads into its own process
set -euo pipefail
ndk=$1
out=$2/arm64-v8a
root=$(cd "$(dirname "$0")/.." && pwd)
srv=$root/server
cc=$(ls -d "$ndk"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android26-clang | head -1)
[ -x "$cc" ] || { echo "no NDK clang under $ndk" >&2; exit 1; }
mkdir -p "$out"
# Player crash frames name these files by offset only: both are linked with a GNU build id, and an unstripped copy of each
# is kept in the symbol store under that id (VKB_SYMBOL_STORE, default ~/.local/share/malibridge-symbols; index.tsv: build
# id, file, git describe, path, date) for tools/vkb-symbolize.py. VKB_SYMBOL_STORE=none: no copy. The APK only gets the
# stripped files, as before (a build id note is 36 bytes).
store=${VKB_SYMBOL_STORE:-$HOME/.local/share/malibridge-symbols}
readelf_=$(dirname "$cc")/llvm-readelf
keep_symbols() {
  [ "$store" = none ] && return 0
  local id
  id=$("$readelf_" -n "$1" | awk '/Build ID:/ {print $3; exit}')
  [ -n "$id" ] || { echo "no build id in $1" >&2; return 1; }
  mkdir -p "$store/$id" && cp "$1" "$store/$id/" &&
    printf '%s\t%s\t%s\t%s\t%s\n' "$id" "$(basename "$1")" "$git" "$store/$id/$(basename "$1")" "$(date -u +%FT%TZ)" >> "$store/index.tsv" &&
    echo "symbols: $(basename "$1") build id $id kept in $store/$id"
}
# the build named in the startup probe's device profile and the session report: the nearest release
# tag (lightweight ones count too, so a tag put on the built commit names it exactly)
git=$(git -C "$root" describe --tags --match 'v[0-9]*' --always --dirty 2>/dev/null || echo unknown)
"$cc" -O2 -g0 -fPIE -pie -Wall -Wno-unused-parameter -Wno-missing-field-initializers \
    -I"$root/third_party/Vulkan-Headers-1.4.341/include" -I"$root/common" -I"$root/common/gen" -I"$srv" \
    -Wl,-z,max-page-size=16384 -Wl,--build-id=sha1 -DVKB_GIT="\"$git\"" \
    -o "$out/libvkbridge_server.so" \
    "$srv"/*.c "$root/common/vkb_wire.c" "$root/common/vkb_caps.c" "$root/common/gen/vkb_gen_structs.c" "$root/common/gen/vkb_gen_server.c" \
    -ldl -llog -lm
keep_symbols "$out/libvkbridge_server.so"
"$(dirname "$cc")/llvm-strip" --strip-unneeded "$out/libvkbridge_server.so"
# In-process is the default on the device: only there does Android hand the server the same
# driver the app gets (VkBridgeNative, server_main.c).
"$cc" -O2 -g0 -fPIC -shared -DVKB_JNI -Wall -Wno-unused-parameter -Wno-missing-field-initializers \
    -I"$root/third_party/Vulkan-Headers-1.4.341/include" -I"$root/common" -I"$root/common/gen" -I"$srv" \
    -Wl,-z,max-page-size=16384 -Wl,--build-id=sha1 -Wl,--no-undefined -Wl,-soname,libvkbridge_jni.so -DVKB_GIT="\"$git\"" \
    -o "$out/libvkbridge_jni.so" \
    "$srv"/*.c "$root/common/vkb_wire.c" "$root/common/vkb_caps.c" "$root/common/gen/vkb_gen_structs.c" "$root/common/gen/vkb_gen_server.c" \
    -ldl -llog -lm
keep_symbols "$out/libvkbridge_jni.so"
"$(dirname "$cc")/llvm-strip" --strip-unneeded "$out/libvkbridge_jni.so"
echo "built $out/libvkbridge_server.so and libvkbridge_jni.so"
