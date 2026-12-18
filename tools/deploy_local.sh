#!/usr/bin/env bash
set -euo pipefail

repo_root=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
sdk_dir=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-"${HOME}/Library/Android/sdk"}}
adb_bin=${ADB:-${sdk_dir}/platform-tools/adb}
apk=${1:-"${repo_root}/app/build/outputs/apk/release/app-release.apk"}

if [[ ! -x "${adb_bin}" ]]; then
    echo "adb not found at ${adb_bin}; set ADB or ANDROID_HOME." >&2
    exit 1
fi
if [[ ! -f "${apk}" ]]; then
    echo "APK not found at ${apk}; run tools/build_local.sh first." >&2
    exit 1
fi

serial=$(python3 "${repo_root}/tools/adb_device.py" --adb "${adb_bin}")

"${adb_bin}" -s "${serial}" install -r --no-incremental "${apk}"
# Nexus: the package this branch builds by default (app/build.gradle, nexusApplicationId); DROIDDECK_PACKAGE names another.
package=${DROIDDECK_PACKAGE:-io.github.jdis03.nexus}
installed_path=$("${adb_bin}" -s "${serial}" shell pm path "${package}" | tr -d '\r')
printf 'Installed on %s: %s\n' "${serial}" "${installed_path}"
