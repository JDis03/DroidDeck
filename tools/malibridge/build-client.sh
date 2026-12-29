#!/usr/bin/env bash
# build-client.sh <dest-root> [cc]: MaliBridge's Linux client from third_party/MaliBridge, with its version beside it.
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
. "${root}/tools/malibridge/release.env"
bash "${root}/third_party/MaliBridge/scripts/build-client-linux.sh" "$@"
# app/build.gradle compares this with the server's version: a stale client may not connect, or may connect and run old code.
echo "${MALIBRIDGE_VERSION}" > "$1/usr/local/share/vkbridge/version"
