#!/bin/bash
# build-ifshim-bionic.sh <out-dir> [ndk]: libmbifshim.so (tools/bionic/ifshim/mbifshim.c) for the Bionic Wine pack (arm64, API 30)
set -e
out=${1:?out dir}; root=$(cd "$(dirname "$0")/.." && pwd)
ndk=${2:-${ANDROID_NDK_HOME:-$(ls -d "$HOME"/Android/Sdk/ndk/* | tail -1)}}
api=30; cc=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android$api-clang
mkdir -p "$out"
"$cc" -O2 -fPIC -shared -fvisibility=hidden -Wall -Werror -Wl,--no-undefined -Wl,-z,max-page-size=16384 -Wl,--build-id=none \
  -Wl,-soname,libmbifshim.so -o "$out/libmbifshim.so" "$root/tools/bionic/ifshim/mbifshim.c"
echo "built $out/libmbifshim.so"
