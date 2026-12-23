#!/bin/bash
# What vkd3d-proton (Proton Experimental's, native d3d12 + DXVK's dxgi) sees through the bridge, by
# tests/d3d12_check.exe: the device at feature level 11_0, the capability tiers, typed UAV formats,
# and every kind of reserved resource (buffer with data through mapped tiles, 2D in RGBA8/BC7/BC1/R32F/D32,
# 3D). Steps, each with a server of its own:
#   1  the desktop driver as it is (the sparse it has): all checks pass
#   2  VKBRIDGE_FAKE_MISSING=sparse + VKD3D_FEATURE_LEVEL=12_0 (what DroidDeck sets on Mali): the device is
#      FL 12_0 (tiled tier 2), the reserved buffer takes data through its mapped tiles (server_emu_sparse.c),
#      2D reserved textures are made (vkd3d's committed fallback); only the 3D one is refused (tier 2 has none)
#   3  the same without a feature level override (what vkd3d says on Mali by itself): FL 11_0, tiled tier 0
#   4  step 2 with VKBRIDGE_EMU_SPARSE=0: no data through the mapped tiles (the control)
#   5-6  the Tab S11's (G925 r49p1) and Tab S10+'s (G720 r44p1) Vulkan profiles on the desktop driver, with and without
#      DroidDeck's VKD3D_FEATURE_LEVEL=12_0 + VKD3D_SHADER_MODEL=6_9: vkd3d on its own says FL 11_0, SM 6.5, tiled tier 0; with
#      them FL 12_0, tiled tier 2, logicOp claimed (the G720 has none), and the reserved buffer still keeps its data
# Needs VKB_WINE_DIR with app/d3d12_check.exe (built with mingw-w64, e.g. in a container:
#   docker run --rm -v $PWD/tests:/src:ro -v <app dir>:/out alpine sh -c 'apk add mingw-w64-gcc &&
#     x86_64-w64-mingw32-gcc -O2 /src/d3d12_check.c -o /out/d3d12_check.exe -ld3d12 -ldxguid -luuid') and Proton Experimental;
# vkd3d's d3d12.dll / d3d12core.dll and DXVK's dxgi.dll are copied into app/ when missing. Skips (exit 0) without them.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
P="$HOME/.steam/steam/steamapps/common/Proton - Experimental/files"
W=${VKB_WINE_DIR:-}
if [ -z "$W" ] || [ ! -f "$W/app/d3d12_check.exe" ] || [ ! -x "$P/bin/wine" ]; then echo "SKIP: needs VKB_WINE_DIR/app/d3d12_check.exe and Proton Experimental"; exit 0; fi
[ -f "$W/app/d3d12core.dll" ] || cp "$P/lib/wine/vkd3d-proton/x86_64-windows/"{d3d12,d3d12core}.dll "$W/app/" || exit 1
[ -f "$W/app/dxgi.dll" ] || cp "$P/lib/wine/dxvk/x86_64-windows/dxgi.dll" "$W/app/" || exit 1
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-d3d12-$$.sock
srv=
start() { # start <env...>
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE VKBRIDGE_PROBE=0 "$@" \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
trap 'kill $srv 2>/dev/null; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
run() { # run <log> [env...]
  local log=$1; shift
  (cd "$W/app" && env WINEPREFIX=$W/pfx WINEDEBUG=-all WINEDLLOVERRIDES="d3d12,d3d12core,dxgi=n,b;mscoree,mshtml=d;winemenubuilder=d" \
     VKD3D_DEBUG=warn VKD3D_LOG_FILE=$work/vkd3d.log VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= "$@" \
     timeout 150 "$P/bin/wine" d3d12_check.exe >"$log" 2>&1)
}
val() { sed -n -E "s/^INFO $2 = ([0-9a-fx]+).*/\1/p;s/^INFO options = .*[ ]$2=([0-9]+).*/\1/p" "$1" | head -1; } # val <log> <name>

start
run $work/1.log
[ "$(val $work/1.log tiled_tier)" -ge 1 ] 2>/dev/null && grep -q "^OK: " $work/1.log
step $? "1 desktop driver: $(grep -E '^(OK|FAILED)' $work/1.log | head -1) (tiled tier $(val $work/1.log tiled_tier))"

start VKBRIDGE_FAKE_MISSING=sparse
run $work/2.log VKD3D_FEATURE_LEVEL=12_0
bad=$(grep '^FAIL ' $work/2.log | grep -vc "reserved_tex3d_rgba8")
[ "$(val $work/2.log max_feature_level)" = 0xc000 ] && [ "$(val $work/2.log tiled_tier)" = 2 ] && [ "$bad" = 0 ] \
  && grep -q "^PASS data written to mapped tiles reads back" $work/2.log && grep -q "^FAIL reserved reserved_tex3d_rgba8" $work/2.log
step $? "2 no sparse, FL 12_0: FL $(val $work/2.log max_feature_level), tiled tier $(val $work/2.log tiled_tier), buffer data $(grep -c '^PASS data written' $work/2.log), $bad unexpected FAIL, 3D refused $(grep -c '^FAIL reserved reserved_tex3d' $work/2.log)"

start VKBRIDGE_FAKE_MISSING=sparse
run $work/3.log
[ "$(val $work/3.log max_feature_level)" = 0xb100 ] && [ "$(val $work/3.log tiled_tier)" = 0 ] \
  && grep -q "^PASS data written to mapped tiles reads back" $work/3.log
step $? "3 no sparse, no override: FL $(val $work/3.log max_feature_level), tiled tier $(val $work/3.log tiled_tier), buffer data $(grep -c '^PASS data written' $work/3.log)"

# control: without the emulation the same game-side calls do not finish with data in the mapped tiles
start VKBRIDGE_FAKE_MISSING=sparse VKBRIDGE_EMU_SPARSE=0
run $work/4.log VKD3D_FEATURE_LEVEL=12_0
! grep -q "^PASS data written to mapped tiles reads back" $work/4.log
step $? "4 emulation off (control): the data check $(grep -c '^PASS data written' $work/4.log) pass(es), $(tail -1 $work/4.log)"

# The real Mali profiles (gpuinfo reports through the Khronos profiles layer, as devprofile_check.sh does): what vkd3d says on
# each by itself and with DroidDeck's overrides. Skipped without the layer, the profiles (devprofile/fetch_devices.sh) or `make devprofile`.
CACHE=${VKB_DEVPROFILE_CACHE:-$HOME/.cache/malibridge-devprofile}
VPL=${VKB_PROFILES_LAYER_DIR:-$CACHE/vp/build/layer}
start_profile() { # start_profile <profile name>; the server on the desktop driver answering as that phone
  local prof=$CACHE/profiles/$1.json mem
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -rf "$work/prof"; mkdir -p "$work/prof"; cp "$prof" "$work/prof/"
  mem=$(python3 -I devprofile/memtable.py "$prof")
  rm -f "$sock"
  env -u VKBRIDGE_HIDE_EXTS -u VKBRIDGE_MODE -u VKBRIDGE_FAKE_MISSING VKBRIDGE_PROBE=0 \
    VK_LAYER_PATH="$VPL:$out/devprofile" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_profiles:VK_LAYER_MALIBRIDGE_devclamp VKB_DEVCLAMP_LOG="$work/devclamp.log" \
    VK_KHRONOS_PROFILES_PROFILE_DIRS="$work/prof" VK_KHRONOS_PROFILES_EMULATE_PORTABILITY=false \
    VK_KHRONOS_PROFILES_SIMULATE_CAPABILITIES=SIMULATE_API_VERSION_BIT,SIMULATE_FEATURES_BIT,SIMULATE_PROPERTIES_BIT,SIMULATE_EXTENSIONS_BIT,SIMULATE_FORMATS_BIT \
    MESA_VK_DEVICE_SELECT=${VKB_DEVPROFILE_GPU:-1002:744c} MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE=1 vk_require_etc2=true vk_require_astc=true \
    ${mem:+VKBRIDGE_FAKE_MISSING=$mem} \
    VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 100); do grep -q 'listening on' "$work/server.log" 2>/dev/null && break; sleep 0.1; done
}
if [ -f "$VPL/VkLayer_khronos_profiles.json" ] && [ -f "$out/devprofile/VkLayer_malibridge_devclamp.json" ] && [ -f "$CACHE/profiles/g925-tabs11-r49p1.json" ] && [ -f "$CACHE/profiles/g720-tabs10-r44p1.json" ]; then
  for gpu in g925-tabs11-r49p1:G925:1 g720-tabs10-r44p1:G720:0; do # name:label:logicOp the driver has
    IFS=: read -r p n lop <<<"$gpu"
    start_profile $p
    run $work/p-$n.log
    [ "$(val $work/p-$n.log max_feature_level)" = 0xb000 ] && [ "$(val $work/p-$n.log highest_shader_model)" = 0x65 ] && [ "$(val $work/p-$n.log tiled_tier)" = 0 ] \
      && [ "$(val $work/p-$n.log typed_uav_additional)" = 0 ] && [ "$(val $work/p-$n.log logic_op)" = $lop ] && grep -q "^PASS data written to mapped tiles reads back" $work/p-$n.log
    step $? "5 $n by itself: FL $(val $work/p-$n.log max_feature_level) (11_0), SM $(val $work/p-$n.log highest_shader_model) (6.5), tiled tier $(val $work/p-$n.log tiled_tier), logicOp $(val $work/p-$n.log logic_op), buffer data $(grep -c '^PASS data written' $work/p-$n.log)"
    run $work/q-$n.log VKD3D_FEATURE_LEVEL=12_0 VKD3D_SHADER_MODEL=6_9
    bad=$(grep '^FAIL ' $work/q-$n.log | grep -vc "reserved_tex3d_rgba8")
    [ "$(val $work/q-$n.log max_feature_level)" = 0xc000 ] && [ "$(val $work/q-$n.log tiled_tier)" = 2 ] && [ "$(val $work/q-$n.log logic_op)" = 1 ] \
      && [ "$(val $work/q-$n.log highest_shader_model)" = 0x69 ] && [ "$bad" = 0 ] && grep -q "^PASS data written to mapped tiles reads back" $work/q-$n.log
    step $? "6 $n with DroidDeck's FL 12_0 / SM 6_9: FL $(val $work/q-$n.log max_feature_level), tiled tier $(val $work/q-$n.log tiled_tier), logicOp claimed $(val $work/q-$n.log logic_op), SM $(val $work/q-$n.log highest_shader_model), $bad unexpected FAIL"
  done
else
  echo "  (no Mali profiles / profiles layer / devprofile layer: steps 5-6 not run)"
fi

if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; fi
[ $fails = 0 ]
