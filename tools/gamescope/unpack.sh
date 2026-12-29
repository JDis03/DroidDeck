#!/usr/bin/env bash
# unpack.sh APK DIR: puts gamescope and its Vulkan layer from the pinned APK (release.env) into the linuxfs folder DIR.
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/release.env"
apk=$1 dir=$2

sha256() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }

take() {
    local path=$1 sha=$2 mode=$3 staged=${dir}/$1.part
    mkdir -p "$(dirname "${staged}")"
    if ! unzip -p "${apk}" "assets/linuxfs/${path}" >"${staged}" || [[ "$(sha256 "${staged}")" != "${sha}" ]]; then
        rm -f -- "${staged}"
        echo "${path} in ${apk} does not match its pinned sha256 ${sha}; not used" >&2
        return 1
    fi
    chmod "${mode}" "${staged}"
    mv -f -- "${staged}" "${dir}/${path}"
}

take usr/local/bin/gamescope "${GAMESCOPE_SHA256}" 755
take usr/lib/libVkLayer_FROG_gamescope_wsi_aarch64.so "${GAMESCOPE_LAYER_SHA256}" 644
