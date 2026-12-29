#!/bin/bash
# Builds the bridge's Vulkan ICD for Android bionic (arm64), for a Bionic Wine process (DroidDeck-Bionic pack):
#   scripts/build-client-bionic.sh <dest-root> [ndk-dir] [api]
# Produces, under <dest-root>:
#   usr/local/lib/vkbridge/libvulkan_droidbridge.so   the Vulkan ICD (bionic)
#   usr/local/share/vkbridge/droidbridge_icd.json     its manifest (library_path is relative: the app rewrites it
#                                                     to the absolute path, as the glibc one's)
#   usr/local/bin/droiddeck-vkbridge-smoke            the self-test (bionic)
# Same sources as scripts/build-client-linux.sh; the pack's floor is API 30 (the default).
set -euo pipefail
d=$1
ndk=${2:-${ANDROID_NDK_HOME:-$(ls -d "$HOME"/Android/Sdk/ndk/* | tail -1)}}
api=${3:-30}
bin=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin
cc=$bin/aarch64-linux-android$api-clang
strip=$bin/llvm-strip
root=$(cd "$(dirname "$0")/.." && pwd)
inc="-I$root/third_party/Vulkan-Headers-1.4.341/include -I$root/common -I$root/common/gen"
mkdir -p "$d/usr/local/lib/vkbridge" "$d/usr/local/share/vkbridge" "$d/usr/local/bin"
"$cc" -O2 -fPIC -shared -fvisibility=hidden -DVKB_CLIENT -Wall -Wno-unused-parameter -Wno-missing-field-initializers \
    $inc -I"$root/client" -I"$root/client/compat" -pthread \
    -Wl,--no-undefined -Wl,-z,nodelete -Wl,-z,max-page-size=16384 -Wl,--build-id=none -Wl,-soname,libvulkan_droidbridge.so \
    -o "$d/usr/local/lib/vkbridge/libvulkan_droidbridge.so" \
    "$root"/client/*.c "$root/common/vkb_wire.c" "$root/common/vkb_caps.c" "$root/common/gen/vkb_gen_structs.c" "$root/common/gen/vkb_gen_client.c" -ldl -llog
"$strip" --strip-unneeded "$d/usr/local/lib/vkbridge/libvulkan_droidbridge.so"
"$cc" -O2 -Wall $inc -I"$root/tests" -Wl,-z,max-page-size=16384 -o "$d/usr/local/bin/droiddeck-vkbridge-smoke" "$root/tests/smoke.c" -ldl
"$strip" --strip-unneeded "$d/usr/local/bin/droiddeck-vkbridge-smoke"
cat > "$d/usr/local/share/vkbridge/droidbridge_icd.json" <<JSON
{"file_format_version": "1.0.0", "ICD": {"library_path": "./libvulkan_droidbridge.so", "api_version": "1.4.341"}}
JSON
echo "built the bionic vkbridge client (API $api) into $d"
