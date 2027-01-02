#!/usr/bin/env bash
# fetch.sh <url> <destination>: a build download. A file of a Droid-Deck release comes from DroidDeck's own GitLab when GitHub
# does not have it (every Droid-Deck repository there has been 404 since 2026-12-28), as DownloadSource.backup does in the app.
# The caller checks the sha256.
set -euo pipefail
url=${1:?URL required}
destination=${2:?destination required}
get() { curl -fsSL --retry 5 --connect-timeout 20 --max-time 1200 --retry-max-time 1800 "$@"; }
if [[ "${url}" =~ ^https://github\.com/Droid-Deck/([^/]+)/releases/download/([^/]+)/([^/]+)$ ]]; then
    project=${BASH_REMATCH[1]} tag=${BASH_REMATCH[2]} name=${BASH_REMATCH[3]}
    # msitools' release moved to the components repository on GitLab
    [[ "${project}/${tag}" != DroidDeck/msitools-0.106-r1 ]] || { project=DroidDeck-Components; tag=build-dependency-msitools-0.106-r1; }
    get -o "${destination}" "${url}" 2>/dev/null && exit 0
    echo "${name}: not on GitHub, trying DroidDeck's GitLab" >&2
    get -o "${destination}" "https://gitlab.com/api/v4/projects/droiddeck%2F${project}/packages/generic/release-files/${tag}/${name}"
else
    get --retry-all-errors -o "${destination}" "${url}"
fi
