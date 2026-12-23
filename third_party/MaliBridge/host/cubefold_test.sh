#!/bin/bash
# Single-pass cube-map geometry shaders folded into multiview vertex shaders (server/spirv_cubefold.c, server/server_cubefold.c;
# Lies of P's D3D11 title on a Mali-G925 tablet: 86 % of the GPU's time in Unreal's one-pass point-light shadow passes).
# Two servers on lavapipe (its own geometry stage and multiview are the reference and the subject), imitating Mali's missing
# clip/cull distances and divisor (as on every Mali the server keeps the shaders' SPIR-V then):
#   1 VKBRIDGE_CUBE_FOLD=0: cubefold_check draws its six cases with the geometry stages and saves every texel;
#   2 the default: the same frame must give every texel the same (depth and colour, all 6 layers, all cases), and the server must
#     say what it did: the cube, flat, Layer-reading and dynamic-depth-clip pipelines folded, the depth-clamp and back-face-cull ones
#     left as they are (with the reason), renderings and secondaries drawn as multiview, the mixed rendering split, and the draw with
#     depth clipping set off kept on its geometry stage.
# The unit (cubefold_unit) checks the recognizer on its own: the test shaders fold, the two refusal shapes are refused.
# Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-cubefold-$$.sock
srv=
start() {
  [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null
  rm -f "$sock"
  env "$@" VKBRIDGE_FAKE_MISSING=clip,cull,divisor VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$work/server.log" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
}
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'kill $srv 2>/dev/null; rm -f "$sock"; rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }

if [ -x "$out/cubefold_unit" ]; then
  "$out/cubefold_unit" >$work/u.log 2>&1
  step $? "unit: $(tail -1 $work/u.log)"
else
  step 1 "unit: cubefold_unit not built"
fi

start VKBRIDGE_CUBE_FOLD=0
timeout 120 "$out/cubefold_check" --out $work/ref.bin >$work/1.log 2>&1
r=$?; stop
! grep -q "cube fold: pipeline .* folded" $work/server.log
step $(( r | $? )) "fold off: the geometry stages draw the reference ($(tail -1 $work/1.log))"
cp $work/server.log $work/server-off.log; : > $work/server.log

start
timeout 120 "$out/cubefold_check" --ref $work/ref.bin --out $work/on.bin >$work/2.log 2>&1
r=$?; stop
grep DIFF $work/2.log | head -5
step $r "fold on: every texel as the geometry stages drew it ($(tail -1 $work/2.log))"
sum=$(grep -o "cube fold: device [0-9]*: .*" $work/server.log | tail -1)
echo "    $sum"
echo "$sum" | grep -q ": 4 pipeline(s) folded, 2 left as they are" ; step $? "the cube, flat, Layer-reading and dynamic-clip pipelines folded, two left"
grep -q "cube fold: pipeline .* left as it is: depth clipping off (clamp 1, clip struct none) and the face culls test the far plane" $work/server.log; step $? "depth clamp: left as it is, the state named"
grep -q "cube fold: pipeline .* folded (6 faces as views, 0 face cull(s) dropped, Layer read as the view)" $work/server.log; step $? "a fragment shader reading Layer: folded, it reads the view"
grep -q "cube fold: pipeline .* folded (6 faces as views, 6 face cull(s) dropped, depth clip dynamic: checked per draw)" $work/server.log; step $? "depth clipping as dynamic state: folded, checked per draw"
echo "$sum" | grep -Eq "; [1-9][0-9]* draw\(s\) kept on the geometry stage, server-wide: depth clipping off at the draw"; step $? "the draw with depth clipping off kept on the geometry stage"
grep -q "cube fold: pipeline .* left as it is: .*not a frustum cull" $work/server.log; step $? "back-face cull: left as it is, reason named"
echo "$sum" | grep -Eq "multiview: [1-9][0-9]* rendering\(s\), [1-9][0-9]* secondar" ; step $? "renderings and secondaries drawn as multiview"
echo "$sum" | grep -Eq "[1-9][0-9]* split" ; step $? "the rendering mixing folded and plain secondaries split"
grep -q "vkCreateDevice: multiview on" $work/server.log; step $? "multiview turned on at device creation"
cmp -s $work/ref.bin $work/on.bin; step $? "texel files byte-identical"

if [ $fails = 0 ]; then echo "OK: cube-map geometry shaders folded, pictures identical"; else echo "FAILED: $fails step(s)"; cp $work/server.log /tmp/cubefold-server.log 2>/dev/null; exit 1; fi
