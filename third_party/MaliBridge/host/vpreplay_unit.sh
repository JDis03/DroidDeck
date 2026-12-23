#!/bin/bash
# vpreplay_unit (GitHub #72): out/vpreplay_unit writes every variant of its modules (server/spirv_vpreplay.c, K = 0..3) and checks
# them itself; then each is run through spirv-val (from PATH, else the NDK's shader-tools, else the vkb-spirv-tools docker image),
# for Vulkan 1.0 (SPIR-V 1.0 modules) or 1.2 (the 1.5 one). Prints the unit's checks, one line per spirv-val, "OK"/"FAILED" last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
val=$(command -v spirv-val || ls -d "$HOME"/Android/Sdk/ndk/*/shader-tools/linux-x86_64/spirv-val 2>/dev/null | tail -1)
run_t=
if [ -z "$val" ]; then
  if docker image inspect vkb-spirv-tools >/dev/null 2>&1; then val=spirv-val; run_t="docker run --rm -u $(id -u):$(id -g) -v $work:$work vkb-spirv-tools"
  else echo "FAILED: no spirv-val (PATH, NDK shader-tools, docker vkb-spirv-tools)"; exit 1; fi
fi
"$out/vpreplay_unit" "$work"; urc=$?
bad=0 n=0
for f in "$work"/*.spv; do
  n=$((n+1))
  case $(basename "$f") in vpindex_vert_*) env=vulkan1.2 ;; *) env=vulkan1.0 ;; esac
  if msg=$($run_t "$val" --target-env $env "$f" 2>&1); then echo "  ok   spirv-val $env $(basename "$f")"
  else echo "  FAIL spirv-val $env $(basename "$f"): $(echo $msg | cut -c1-300)"; bad=$((bad+1)); fi
done
[ $n -ge 16 ] || { echo "  FAIL only $n variants written"; bad=$((bad+1)); }
if [ $urc = 0 ] && [ $bad = 0 ]; then echo "OK: unit and $n variants spirv-val clean"; else echo "FAILED: unit rc $urc, $bad of $n spirv-val"; exit 1; fi
