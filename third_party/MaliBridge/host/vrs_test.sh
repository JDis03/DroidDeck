#!/bin/bash
# VKBRIDGE_HIDE_VRS (server_emu.c): VK_KHR_fragment_shading_rate not offered to a game. Why: on a Mali-G925 tablet
# Elden Ring, RE Village and Lies of P (vkd3d-proton) flicker, repeat frames and fault with it offered and run right with it
# hidden (11-20/11-21: the guest-only VKBRIDGE_HIDE_EXTS=VK_KHR_fragment_shading_rate; players had nothing). On the desktop
# driver, a server of its own, the device extensions as vulkaninfo lists them through the bridge:
#   1  as it is: the driver's VK_KHR_fragment_shading_rate offered (SKIP when the driver lacks it);
#   2  =1 in <cache dir>/env: not offered;
#   3  =1 in one game's preset (<cache dir>/presets/<appid>.env): hidden for that game only;
#   4  the built-in rows (Elden Ring 1245620, RE Village 1196590, Lies of P 1627720) exist: on this non-Mali GPU each is said as
#      not tested here, with the line to try.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache/presets"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-vrs-$$.sock
log=$work/server.log
srv=
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] || rm -rf "$work"' EXIT
command -v vulkaninfo >/dev/null || { echo "OK: 0 steps (SKIP: no vulkaninfo)"; exit 0; }
rm -f "$sock"
# the server on the plain host driver: run_tests' Mali profile shim (LD_PRELOAD, mali_profile.sh) hides the driver's VRS, and
# what is checked here is the server's own enumeration filter
env -u LD_PRELOAD -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_SERVER_HIDE_EXTS -u VKBRIDGE_HIDE_VRS -u VKBRIDGE_MODE \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
srv=$!
for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.1; done
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API SteamAppId
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
# setenv <lines>: <cache dir>/env, which the server reads again at each device (a device made for it)
setenv() { printf '%s\n' "$@" > "$cache/env"; timeout 60 "$out/vkbridge-smoke" >/dev/null 2>&1; }
# names [env...]: VK_KHR_fragment_shading_rate if offered

names() { timeout 60 env "$@" vulkaninfo 2>/dev/null | grep -o 'VK_KHR_fragment_shading_rate' | sort -u | tr '\n' ' '; }

setenv ""
base=$(names)
[ -n "$base" ] || { echo "OK: 0 steps (SKIP: the driver has no VK_KHR_fragment_shading_rate)"; exit 0; }
step 0 "1 as it is: offered: $base"

setenv VKBRIDGE_HIDE_VRS=1
got=$(names)
[ -z "$got" ] && grep -q "VK_KHR_fragment_shading_rate not offered (VKBRIDGE_HIDE_VRS" "$log"
step $? "2 =1: offered: ${got:-none}"

setenv ""
echo VKBRIDGE_HIDE_VRS=1 > "$cache/presets/4242.env"
game=$(names SteamAppId=4242)
other=$(names SteamAppId=4343)
[ -z "$game" ] && [ "$other" = "$base" ] && grep -q "preset for steam4242: VKBRIDGE_HIDE_VRS=1" "$log"
step $? "3 one game's preset: that game offered ${game:-none}, another ${other:-none}"

said=0
for a in 1245620 1196590 1627720; do
  names SteamAppId=$a >/dev/null
  grep -q "preset for steam$a: a built-in preset exists but was not tested on .*VKBRIDGE_HIDE_VRS=1" "$log" && said=$((said+1))
done
[ $said = 3 ] && [ "$(names SteamAppId=1245620)" = "$base" ]
step $? "4 built-in rows for Elden Ring, RE Village, Lies of P: $said of 3 said as untested on this GPU (not applied)"

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
