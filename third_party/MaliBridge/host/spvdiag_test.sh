#!/bin/bash
# The terrain-split diagnostic rewrites (server/spirv_diag.c: VKBRIDGE_TESS_FORCE_ONE / VKBRIDGE_TRIVIAL_FS, Witcher 3 fps 11-22) on their
# own: tests/spvdiag_unit.c runs them on dxil-spirv-shaped shaders; every output must pass spirv-val (Vulkan 1.1), TESS_FORCE_ONE must
# put min(level, 1) (OpFOrdLessThan + OpSelect against 1.0) on every level store and nothing else, TRIVIAL_FS must leave the entry
# point only constant stores and a return. spirv-val / spirv-dis from SPIRV_TOOLS (default: the NDK's shader-tools, then PATH);
# without them the validation steps SKIP. The device path (the hang layer) is w3tess_test steps 9-12.
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
trap '[ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
tools=${SPIRV_TOOLS:-$(ls -d $HOME/Android/Sdk/ndk/*/shader-tools/linux-x86_64 2>/dev/null | tail -1)}
val=$tools/spirv-val dis=$tools/spirv-dis
[ -x "$val" ] || val=$(command -v spirv-val)
[ -x "$dis" ] || dis=$(command -v spirv-dis)
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
r=$("$out/spvdiag_unit" "$work")
rcof() { grep "^$1 " <<<"$r" | grep -o 'rc=[-0-9]* n=[0-9]*'; }
[ "$(rcof tesc_whole)" = "rc=1 n=2" ] && [ "$(rcof tesc_elem)" = "rc=1 n=6" ] && [ "$(rcof tesc_frag)" = "rc=0 n=0" ]
step $? "TESS_FORCE_ONE: whole-array $(rcof tesc_whole) (want rc=1 n=2), per element $(rcof tesc_elem) (want rc=1 n=6), on a fragment shader $(rcof tesc_frag)"
[ "$(rcof fs_flat)" = "rc=1 n=1" ] && [ "$(rcof fs_cf)" = "rc=1 n=2" ] && [ "$(rcof fs_depth)" = "rc=-2 n=0" ] && [ "$(rcof fs_tesc)" = "rc=0 n=0" ]
step $? "TRIVIAL_FS: flat $(rcof fs_flat), control flow $(rcof fs_cf) (want n=2), depth $(rcof fs_depth) (want rc=-2), on a TCS $(rcof fs_tesc)"
if [ -x "$val" ] && [ -x "$dis" ]; then
  bad=
  for f in "$work"/*.spv; do "$val" --target-env vulkan1.1 "$f" >"$work/val.txt" 2>&1 || bad="$bad $(basename "$f"): $(head -1 "$work/val.txt")"; done
  [ -z "$bad" ]
  step $? "spirv-val (vulkan1.1) on every output:${bad:- all valid}"
  e=$("$dis" "$work/tesc_elem.spv")
  nsel=$(grep -c 'OpSelect %float' <<<"$e"); nlt=$(grep -c 'OpFOrdLessThan %bool' <<<"$e")
  w=$("$dis" "$work/tesc_whole.spv")
  wsel=$(grep -c 'OpSelect %float' <<<"$w"); wcc=$(grep -c 'OpCompositeConstruct %_arr_float' <<<"$w")
  [ "$nsel" = 6 ] && [ "$nlt" = 6 ] && [ "$wsel" = 6 ] && [ "$wcc" = 2 ]
  step $? "TESS_FORCE_ONE code: per element $nsel selects / $nlt less-thans (want 6 / 6), whole-array $wsel selects in $wcc arrays (want 6 / 2)"
  c=$("$dis" "$work/fs_cf.spv")
  # the entry point is the shader's last function
  body=$(awk '/ OpFunction /{buf=""} {buf=buf $0 "\n"} END{printf "%s", buf}' <<<"$c")
  ops=$(grep -o 'Op[A-Za-z]*' <<<"$body" | sort | uniq -c | tr -s ' ' | tr '\n' ' ')
  ! grep -q 'OpKill\|OpFunctionCall\|OpBranch\|OpLoad' <<<"$body" && [ "$(grep -c 'OpStore' <<<"$body")" = 2 ] && grep -q 'OpReturn' <<<"$body" &&
    ! grep -q '"mixed"\|RelaxedPrecision' <<<"$c" && grep -q 'NoContraction' <<<"$c" && grep -q 'OpVariable %_ptr_Function_v4float Function' <<<"$body"
  step $? "TRIVIAL_FS code: entry point body:$ops(2 stores + return, the local kept, the removed value's name/decoration gone, the helper's kept)"
else
  echo "  SKIP spirv-val / spirv-dis not found (SPIRV_TOOLS)"
fi
[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps steps"
[ $fails = 0 ]
