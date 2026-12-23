#!/bin/bash
# BC fast converters' GPU gate (server_probe.c vkb_bc_fast_gate): VKBRIDGE_BC_FAST defaults on, and the bc_variants probe checks the
# BC_FAST variants, only on a GPU measured as strong (G720, G925, Immortalis spellings included; G615 with 5+ cores, whose fast variants
# wait for the second start's probe); every other GPU (G68, G57,
# G615 MC2, an unknown name) behaves exactly as test47 did: no BC_FAST variants, and the probe as test47 ran it (table and palette
# variants only, so its cost is test47's, not the fast set's 65 s on a G68). VKB_T47_OUT=<a test47 (3c396c2) host/out> adds the
# comparison: the same G68-named run on test47's server must choose the same converter variants and probe the same number. An
# VKBRIDGE_BC_FAST wins both ways. VKBRIDGE_TEST_BC_GPU stands in for the GPU's name. Prints "ok"/"FAIL" per case and "OK:"/"FAILED:" last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bcgate-$$.sock
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
# VKB_KEEP=1: the work dir (server logs, cache) stays for reading (keep it under TMPDIR on P8, never a tmpfs)
trap 'stop; rm -f "$sock"; if [ -n "${VKB_KEEP:-}" ]; then echo "kept: $work"; else rm -rf "$work"; fi' EXIT
# run <name> <gpu name or -> [server env...]: $slog
run() {
  local name=$1 gpu=$2; shift 2
  local g=(); [ "$gpu" != - ] && g=(VKBRIDGE_TEST_BC_GPU="$gpu")
  stop; rm -f "$sock"; [ -n "${KEEP_CACHE:-}" ] || rm -rf "$work/c"; mkdir -p "$work/c"
  slog=$work/$name.server.log
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_PROBE -u VKBRIDGE_PROBE_BCV_FAKE -u VKBRIDGE_BC_FAST -u VKBRIDGE_TEST_BC_GPU -u VKBRIDGE_BC_ONE_DISPATCH -u VKBRIDGE_BC_PALETTE \
      -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_PROBE_BUDGET_S=200 VKBRIDGE_FAKE_MISSING=bc "${g[@]}" "$@" \
      VK_DRIVER_FILES=${SRV_ICD:-${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json}} VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  # a client creates the device (the BC emulation starts then)
  timeout 120 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    "$out/bcupload_check" --pattern dxvk3 --count 1 --frames 1 >"$work/$name.out" 2>&1
  for _ in $(seq 100); do grep -q "BC fast converters" "$slog" && break; sleep 0.1; done
  # WAIT_BCV: the bc_variants probe runs on the server's background thread when the profile is cached; wait for its line
  [ -n "${WAIT_BCV:-}" ] && for _ in $(seq 1200); do grep -q "probe: bc_variants" "$slog" && break; sleep 0.1; done
  # ... and for its answer in the profile: the line is logged before the profile is written, and a stop between the two left
  # start 1's answer on file, so start 3 probed again and 'nothing probed again' failed (G615 or G1 cases at random, 11-18)
  [ -n "${WAIT_BCV:-}" ] && grep -q "probe: bc_variants .*fast variants only" "$slog" &&
    for _ in $(seq 100); do grep -q '"bc_variants".*fast variants only' "$work"/c/probe-*.json 2>/dev/null && break; sleep 0.1; done
  stop
}
# 11-20: a deferred GPU's start 1 does not USE the fast variants either (before: the probe's PASS dropped the 'fast
# left out' flags, so start 1 ran them unchecked on G615 MC5+ / G1-Ultra): no 'less state a thread' converter, no 'BC7 -> ASTC fast'
# in the new variants, and the line that says why
unchecked_off() { ! grep -q "less state a thread" "$1" && ! grep -q "new converter variants (.*BC7 -> ASTC fast" "$1" &&
  grep -q "BC fast converters: not used this start (their check on this driver is owed: the next start)" "$1"; }
probe_ran() { grep -q "probe: bc_variants  *\(pass\|fail\|hang\)" "$slog"; }
case_() { # <name> <gpu> <expect: on|off|forced-on|forced-off> [env...]
  local name=$1 gpu=$2 want=$3; shift 3
  run "$name" "$gpu" "$@"
  local ok=1 line; line=$(grep -o "BC fast converters: .*" "$slog" | head -1)
  case $want in
    on)  grep -q "BC fast converters: on (measured GPU)" "$slog" && probe_ran && grep -q "BC1 -> ETC2 palette search with less state a thread" "$slog" || ok=0;;
    off) grep -q "BC fast converters: off (not in the measured list: " "$slog" && probe_ran && ! grep -q "less state a thread" "$slog" &&
         ! grep -q "BC emulation: new converter variants (.*BC7 -> ASTC fast" "$slog" && ! grep -q "palette fast\|ASTC fast" "$slog" &&
         grep -q "new converter variants (one dispatch a run, palette search)" "$slog" || ok=0;;
    # deferred (11-20: every Valhall-or-newer Mali): start 1 = exactly an off GPU's probe (no fast variants built or
    # probed), the gate line names the wide rule, the fast variants are left for the next start's probe
    deferred) grep -q "BC fast converters: on (Valhall-or-newer Mali, not measured on this model: " "$slog" && probe_ran &&
         grep -q "fast variants: checked on the next start" "$slog" && ! grep "probe: bc_variants" "$slog" | grep -q "palette fast\|ASTC fast" &&
         unchecked_off "$slog" || ok=0;;
    forced-on)  grep -q "BC fast converters: VKBRIDGE_BC_FAST=1 decides" "$slog" && probe_ran && grep -q "BC1 -> ETC2 palette search with less state a thread" "$slog" || ok=0;;
    forced-off) grep -q "BC fast converters: VKBRIDGE_BC_FAST=0 decides" "$slog" && ! grep -q "palette search with less state a thread" "$slog" || ok=0;;
  esac
  if [ $ok = 1 ]; then echo "ok   $name ($gpu): $want; $line"; else echo "FAIL $name ($gpu): wanted $want; $line"; fails=$((fails+1)); grep -h "BC fast\|probe: bc_variants\|startup probe" "$slog" | head -5 | sed 's/^/     /'; fi
}
case_ g925 "Mali-G925-Immortalis MC12" on
case_ g925b "Immortalis-G925" on
case_ g720 "Mali-G720-Immortalis MC10" on
case_ g720b "Immortalis-G720 MC10" on
# 11-20 (BROADFIX #1): every Valhall-or-newer Mali is deferred (start 1 as before, fast variants checked on start 2):
# 62 player installs on these models, 42 with 'cause=bc' hitches in 11-10..11-20 uploads
case_ g68 "Mali-G68" deferred
case_ g68mc4 "Mali-G68 MC4" deferred
case_ g57 "Mali-G57 MC2" deferred
case_ g77 "Mali-G77 MC9" deferred
case_ g78 "Mali-G78 MC14" deferred
case_ g78ae "Mali-G78AE MC8" deferred
case_ g610 "Mali-G610 MC4" deferred
case_ g710 "Mali-G710 MC10" deferred
case_ g715 "Mali-G715" deferred
case_ g715i "Mali-G715-Immortalis MC11" deferred
case_ g715i2 "Immortalis-G715 MC11" deferred
case_ g310 "Mali-G310" deferred
case_ g510 "Mali-G510 MC2" deferred
case_ g620 "Mali-G620 MC4" deferred
case_ g625 "Mali-G625 MC4" deferred
case_ g725 "Mali-G725 MC10" deferred
# Bifrost / Midgard and other vendors stay as before
case_ g52 "Mali-G52 MC2" off
case_ g76 "Mali-G76 MC4" off
case_ g72 "Mali-G72 MP3" off
case_ g71 "Mali-G71 MP8" off
case_ g31 "Mali-G31 MP2" off
case_ t880 "Mali-T880" off
case_ pvr "PowerVR D-Series DXT-48-1536 MC1" off
case_ maleoon "Maleoon 910" off
case_ adreno "Adreno (TM) 740" off
# the switch back to the measured list only
case_ g68-wide0 "Mali-G68" off VKBRIDGE_BC_FAST_VALHALL=0
# a deferred GPU whose first probe hangs (a Galaxy A17 G57 11-20: 'BC7->ASTC table: HANG (interrupted at the limit)'): every new
# variant off by the probe's flags; the 'not used this start (... owed: the next start)' line must not say a check is owed
# (a hung answer is never redone), and no fast converter is used
run g68-hang "Mali-G68" "VKBRIDGE_PROBE_BCV_FAKE=BC1 decode table:hang" VKBRIDGE_PROBE_TX_TIMEOUT_S=2
if grep -q "probe: bc_variants  *hang" "$slog" && ! grep -q "not used this start" "$slog" && ! grep -q "less state a thread" "$slog"; then
  echo "ok   g68-hang: hung first probe -> fast off by the probe's flags, no 'owed' line"
else echo "FAIL g68-hang: $(grep -o 'probe: bc_variants .*' "$slog" | head -1 | cut -c1-120) | owed lines $(grep -c 'not used this start' "$slog") | less-state $(grep -c 'less state a thread' "$slog")"; fails=$((fails+1)); fi
# G615 with 5 or more cores (MC5 / MC6: player probes BC7->ASTC median 1560 / 2141 ms, inside the
# measured G720 MC7 2287 / G925 MC11 2307); the 2-core G615 (4184 ms) and a name without its core count stay off.
# A G615's first start must not probe longer than before (11-17): start 1 = exactly the off GPUs' probe (same variants, same
# count as the G68-named run) with the fast variants left for the next start; start 2 (same cache) checks only the fast variants
# (the others from the kept verdict); start 3: kept verdict, no builds.
cnt() { grep -o "[0-9]* same as the old variants" "$1" | head -1 | grep -o "^[0-9]*"; }
# The fast variants convert to ETC2 / ASTC: only a server GPU that samples them builds them (lavapipe skips them all). As
# bcfirst_test: VKB_BC_TX_ICD, else the PC's RADV when no game or Wine runs; without one the G615 steps say so and are skipped.
txicd=${VKB_BC_TX_ICD:-}
if [ -z "$txicd" ] && [ -f /usr/share/vulkan/icd.d/radeon_icd.json ] && ! pgrep -f '\.exe|steam_app|wine|Roblox' >/dev/null; then
  txicd=/usr/share/vulkan/icd.d/radeon_icd.json
fi
# line number of the first match (0 = none)
lno() { grep -n -m1 "$1" "$2" | cut -d: -f1 | grep . || echo 0; }
g615_starts() { # <name> <gpu>
  local name=$1 gpu=$2 ok=1 n1 n2 nref
  if [ -z "$txicd" ]; then echo "ok   $name ($gpu): skipped (no server GPU that samples ETC2/ASTC: set VKB_BC_TX_ICD; RADV not used while a game or Wine runs)"; return; fi
  SRV_ICD=$txicd run "$name-ref" "Mali-G76 MC4"; nref=$(cnt "$slog")  # an off GPU (Bifrost; the G68 is deferred since 11-20)
  SRV_ICD=$txicd run "$name-1" "$gpu"; n1=$(cnt "$slog")
  grep -q "BC fast converters: on (measured GPU)" "$slog" && probe_ran && [ -n "$n1" ] && [ "$n1" = "$nref" ] && grep -q "fast variants: checked on the next start" "$slog" &&
    ! grep "probe: bc_variants" "$slog" | grep -q "palette fast\|ASTC fast" && unchecked_off "$slog" || ok=0
  local l1; l1=$(grep -o "probe: bc_variants .*" "$slog" | head -1 | cut -c1-220)
  # start 2: the fast variants alone, on the background thread: the device is up (its 'BC fast converters' line) before the probe ends
  WAIT_BCV=1 KEEP_CACHE=1 SRV_ICD=$txicd run "$name-2" "$gpu" VKBRIDGE_PROBE_BUDGET_S=1; n2=$(cnt "$slog")
  # background = after the start's own probe step ('continue in the background'). Start 2 runs at a device-like probe budget
  # (VKBRIDGE_PROBE_BUDGET_S=1; the default is 6 s): the redo goes the background way whatever the host can build, so the
  # order is checked here too (at the test's 200 s an incomplete start-1 profile, its wait_eintr cut by the stop, finished it
  # in the foreground)
  local ldev lprb lbg; ldev=$(lno "BC fast converters: on" "$slog"); lprb=$(lno "probe: bc_variants" "$slog"); lbg=$(lno "continue in the background" "$slog")
  # Start 2 runs with the SAME bridge build as start 1, so its startup profile is cached (probe-*.json has start 1's bc_variants
  # result): the deferred check must still run (a device keeps one build for many starts; without it the fast converters wait for
  # the next bridge update). Up to 4 fast variants built; a server GPU that samples neither ETC2 nor ASTC (the host's lavapipe and
  # RADV) skips all 4: '0 same as the old variants, 4 skipped'. Meanwhile this session keeps start 1's answers (the other variants
  # in use from the first BC image, no wait for the probe).
  local n2ok=0; { [ -n "$n2" ] && [ "$n2" -ge 1 ] && [ "$n2" -le 4 ]; } && n2ok=1
  [ "$n2" = 0 ] && grep "probe: bc_variants" "$slog" | grep -q "0 same as the old variants, 4 skipped (target not sampled here)" && n2ok=1
  # (a profile from start 1 is read: 'cached profile' when complete, 'continuing an earlier run' when the test's stop cut a
  # background probe of start 1 such as wait_eintr)
  grep -q "probe: cached profile\|probe: device profile\|continuing an earlier run" "$slog" && grep -q "fast variants only (the others: kept verdict)" "$slog" && [ $n2ok = 1 ] &&
    [ "$ldev" -gt 0 ] && [ "$lbg" -gt 0 ] && [ "$lprb" -gt "$lbg" ] && grep -q "new converter variants (.*) built in the background from the first BC image" "$slog" || ok=0
  local l2; l2=$(grep -o "probe: bc_variants .*" "$slog" | head -1 | cut -c1-220)
  # start 3: the profile now holds start 2's answer, which matches the kept verdict: nothing probed again
  # (no WAIT_BCV: nothing may be left for the background; the start's own lines say so before the client connects)
  KEEP_CACHE=1 SRV_ICD=$txicd run "$name-3" "$gpu"
  grep -q "probe: cached profile\|continuing an earlier run" "$slog" && ! grep -q "probe: bc_variants\|BC fast variants' check" "$slog" &&
    grep '"bc_variants"' "$work"/c/probe-*.json | grep -q "fast variants only" || ok=0
  if [ $ok = 1 ]; then echo "ok   $name ($gpu): start 1 probes $n1 = G76's $nref, fast not used (fast left for the next start), start 2 (cached profile) only the fast ($n2, background: line $lbg before probe line $lprb), start 3 nothing probed again"
  else echo "FAIL $name ($gpu): start 1 '${n1:-?}' vs G76 '${nref:-?}' :: $l1 || start 2 '${n2:-?}' device line $ldev background line $lbg probe line $lprb :: $l2"; fails=$((fails+1)); fi
}
g615_starts g615 "Mali-G615 MC6"
g615_starts g615mc5 "Mali-G615 MC5"
# Mali-G1-Ultra (5th-gen Arm GPU, the G925's family; a player's Tab S12 Ultra, Dimensity 9500, MC12): fight-start BC hitches
# 147-395 ms with BC1->ETC2 at the default search 8.02 ms/Mtex, the converter the fast variants speed up most on the G925 (-40..-58 %).
# Deferred like the G615: start 1 probes exactly what an unmeasured GPU probes; the fast variants are checked on start 2.
g615_starts g1ultra "Mali-G1-Ultra MC12"
g615_starts g1ultra-bare "Mali-G1-Ultra"
# A fast variant that differs on start 2 stays off for good: start 3 reads it from the kept verdict, no rebuild
# (VKBRIDGE_TEST_BCV_FAKE_KEEP=1: a fake variant answer is kept like a real one; without it a fake run keeps nothing)
if [ -n "$txicd" ]; then
  ok=1
  SRV_ICD=$txicd run g615f-1 "Mali-G615 MC6"
  WAIT_BCV=1 KEEP_CACHE=1 SRV_ICD=$txicd run g615f-2 "Mali-G615 MC6" "VKBRIDGE_PROBE_BCV_FAKE=BC1->ETC2 palette fast:differ" VKBRIDGE_TEST_BCV_FAKE_KEEP=1
  l2=$(grep -o "probe: bc_variants .*" "$slog" | head -1 | cut -c1-260)
  # the fake acts on a built variant: a server GPU that samples neither ETC2 nor ASTC skips all 4 fast ones (the host)
  nosample=0; echo "$l2" | grep -q "fast variants only.*0 same as the old variants, 4 skipped (target not sampled here)" && nosample=1
  if [ $nosample = 1 ]; then echo "ok   g615 fast differs: skipped (no server GPU here samples ETC2/ASTC; start 2 checked the fast variants only)"; else
  echo "$l2" | grep -q "fast variants only" && echo "$l2" | grep -q "BC1->ETC2 palette fast: DIFFERS" || ok=0
  WAIT_BCV=1 KEEP_CACHE=1 SRV_ICD=$txicd run g615f-3 "Mali-G615 MC6"
  l3=$(grep -o "probe: bc_variants .*" "$slog" | head -1 | cut -c1-260)
  echo "$l3" | grep -q "kept verdict for this GPU, driver and converter set" && grep -q "off:.* BC1->ETC2 palette fast" "$slog" || ok=0
  if [ $ok = 1 ]; then echo "ok   g615 fast differs: off on start 2, kept off on start 3 (no rebuild)"; else echo "FAIL g615 fast differs: start 2 :: $l2 || start 3 :: $l3"; fails=$((fails+1)); fi
  fi
fi
case_ g615mc2 "Mali-G615 MC2" deferred
case_ g615bare "Mali-G615" deferred
case_ g6150 "Mali-G6150 MC6" off
case_ g7205 "Mali-G7205" off
# the G1 family's smaller parts are not measured: deferred like the other Valhall-or-newer parts (look-alike names stay off)
case_ g1pro "Mali-G1-Pro MC6" deferred
case_ g1prem "Mali-G1-Premium MC8" deferred
case_ g1bare "Mali-G1 MC4" off
case_ g1ultrax "Mali-G1-UltraX MC12" off
case_ unknown - off
case_ g925-env0 "Mali-G925-Immortalis MC12" forced-off VKBRIDGE_BC_FAST=0
case_ g68-env1 "Mali-G68" forced-on VKBRIDGE_BC_FAST=1
# the converter variants chosen and the probe, as a comparable summary of a log
summ() { { grep -o "BC emulation: new converter variants ([^)]*)" "$1"; grep -o "probe: bc_variants  *[a-z]* *[0-9.]* ms[^;]*[0-9]* same as the old variants[^-]*" "$1" | sed 's/ [0-9.]* ms//; s/  */ /g';
           grep -o "BC emulation: BC1 -> ETC2 and BC4 / BC5 -> EAC search\|BC emulation: BC1 -> ETC2 search the blocks' palettes\|one dispatch a run of regions (VKBRIDGE_BC_ONE_DISPATCH default" "$1"; } | sort; }
if [ -n "$VKB_T47_OUT" ] && [ -x "$VKB_T47_OUT/vkbridge-server" ]; then
  run ours-g68 "Mali-G68"
  cp "$slog" "$work/ours-g68.log"
  o2=$out; out=$VKB_T47_OUT; icd=$VKB_T47_OUT/vkbridge_icd.json
  run t47-g68 -
  cp "$slog" "$work/t47-g68.log"; out=$o2
  a=$(summ "$work/ours-g68.log"); b=$(summ "$work/t47-g68.log")
  tms() { grep -o "probe: bc_variants  *[a-z]* *[0-9.]* ms" "$1" | grep -o "[0-9.]* ms"; }
  # the old variants' count and times: test47 has no BC_FAST variants, ours skips them here
  na=$(grep -o "[0-9]* same as the old variants" "$work/ours-g68.log" | head -1); nb=$(grep -o "[0-9]* same as the old variants" "$work/t47-g68.log" | head -1)
  if [ "$a" = "$b" ] && [ -n "$a" ]; then echo "ok   G68 off == test47: same variants chosen and probed ($na vs $nb); probe $(tms "$work/ours-g68.log") vs test47 $(tms "$work/t47-g68.log")"; echo "$a" | sed 's/^/       /'
  else echo "FAIL G68 off != test47"; diff <(echo "$a") <(echo "$b") | sed 's/^/     /'; fails=$((fails+1)); fi
fi
if [ $fails = 0 ]; then echo "OK: BC fast converters measured on G720 / G925 / G615 MC5+ / G1-Ultra, deferred on every other Valhall-or-newer Mali, off elsewhere; env override both ways"; exit 0; else echo "FAILED: $fails case(s)"; exit 1; fi
