#!/usr/bin/env bash
# build-server.sh <ndk> <out>: MaliBridge's Android server from third_party/MaliBridge.
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
. "${root}/tools/malibridge/release.env"
export MALIBRIDGE_VERSION
export VKB_SYMBOL_STORE=${VKB_SYMBOL_STORE:-"${root}/app/build/malibridge-symbols"}
# SPIRV-Tools only serves No Man's Sky's texture encoders. Upstream's script would build it with the NDK into the home
# folder and link it.
export VKB_SPVTOOLS=${VKB_SPVTOOLS:-none}
# Upstream's script names the build with git describe, which inside this repository would name DroidDeck's commit.
git() { echo "${MALIBRIDGE_VERSION}"; }
export -f git
exec bash "${root}/third_party/MaliBridge/scripts/build-server-android.sh" "$@"
