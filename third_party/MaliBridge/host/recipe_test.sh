#!/bin/bash
# Pipeline recipes (server_recipe_layer.c) on the desktop driver, with a server of its own (its own socket and cache
# directory; switches through <cache dir>/env, read again at every device):
#   1  record once: a Steam game's graphics pipelines and the objects they name go into <cache dir>/steam<id>.vkrcp, and a
#      second session with the same contents (new handles) adds nothing; VKBRIDGE_RECIPE=0 (and unset) makes no file;
#   2  replay hits the cache: with the game's .vkpc removed (a cold start: a driver update, another device), the replay
#      compiles the recipe at the device's start, and every pipeline the game then makes is a pipeline cache find
#      ('0 listed at the start, N of them found, 0 new'); the same cold start with VKBRIDGE_RECIPE=2 (record only, the A
#      arm) has them all new; a third session with the cache warm makes nothing (all skipped, no objects made);
#   3  memory pressure: the replay stops for the session when memory is low (VKBRIDGE_TEST_RECIPE_LOWMEM_AFTER=N: low after N
#      compiles; =0 low from the start) and the game's own pipelines are all made;
#   4  a torn file (a killed game mid-write): the next start cuts it at the last whole record, says so, replays the rest and
#      records the lost one again;
#   5  the recording's cost on the game's thread is said (us per create) and stays under VKBRIDGE_TEST_RECIPE_MAX_US (300).
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
work=$(mktemp -d)
cache=$work/c
mkdir -p "$cache"
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-recipe-$$.sock
log=$work/server.log
VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/radeon_icd.json} VK_ICD_FILENAMES= \
    "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$cache" >/dev/null 2>&1 &
srv=$!
trap 'kill $srv 2>/dev/null; rm -f "$sock"; if [ -n "$KEEP" ]; then echo "kept $work"; else rm -rf "$work"; fi' EXIT
for _ in $(seq 50); do [ -S "$sock" ] && break; sleep 0.1; done
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset SteamAppId SteamGameId VKBRIDGE_PCACHE_KEY
fails=0
step() { if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
setenv() { printf '%s\n' "$@" >"$cache/env"; }
rcp() { ls "$cache"/steam"$1"-*.vkrcp 2>/dev/null | head -1; }  # one file per engine fingerprint (11-29) and GPU (12-01)
rcpn() { ls "$cache"/steam"$1"-*.vkrcp 2>/dev/null | wc -l; }
fsize() { [ -f "$1" ] && stat -c %s "$1" || echo 0; }
cold() { rm -f "$cache"/*-steam"$1".vkpc "$cache"/*-steam"$1".vkpc.keys "$cache"/*-steam"$1".keys "$cache"/*-steam"$1".vkpc.*.rcpdone; }
# the server log from line $1 on
since() { tail -n +"$1" "$log"; }
mark() { wc -l <"$log"; }
# run the app until its device's replay ended (or 20 s), then let it make its pipelines
run_after_replay() {
    local id=$1 m=$2; shift 2
    local go=$work/go-$id-$RANDOM
    SteamAppId=$id "$out/recipe_check" --wait-file "$go" "$@" >"$work/app-$id.log" 2>&1 &
    local app=$!
    for _ in $(seq 200); do since "$m" | grep -q "recipe replay: device [0-9]*: .*: \(done\|stopped\)" && break; sleep 0.1; done
    touch "$go"
    wait $app
}

# 1 record once
setenv "VKBRIDGE_RECIPE=1"
m=$(mark)
SteamAppId=4301 "$out/recipe_check" --count 24 >$work/1a.log 2>&1
s1=$(fsize "$(rcp 4301)")
since "$m" | grep -q "recipe game side: device [0-9]*: 24 creates, 0 in the recipe .* not in it; recorded +[0-9]* records"
r1=$?
m=$(mark)
SteamAppId=4301 "$out/recipe_check" --count 24 >$work/1b.log 2>&1
s2=$(fsize "$(rcp 4301)")
since "$m" | grep -q "recipe game side: device [0-9]*: 24 creates, 24 in the recipe .* 0 not in it; recorded +0 records"
r2=$?
[ "$r1" = 0 ] && [ "$r2" = 0 ] && [ "$s1" -gt 16 ] && [ "$s1" = "$s2" ] && grep -q "OK: 24" $work/1a.log && grep -q "OK: 24" $work/1b.log
step $? "record once: $s1 bytes after session 1, $s2 after session 2 (same contents, new handles)"
setenv "VKBRIDGE_RECIPE=0"
SteamAppId=4302 "$out/recipe_check" --count 4 >$work/1c.log 2>&1
rm -f "$cache/env"
SteamAppId=4303 "$out/recipe_check" --count 4 >$work/1d.log 2>&1
[ ! -f "$(rcp 4302)" ] && [ ! -f "$(rcp 4303)" ] && grep -q "OK: 4" $work/1c.log && grep -q "OK: 4" $work/1d.log
step $? "VKBRIDGE_RECIPE=0 and unset: no recipe file"

# 2 replay hits the cache (cold .vkpc), the A arm (record only), then a warm third session
setenv "VKBRIDGE_RECIPE=1"
cold 4301
m=$(mark)
run_after_replay 4301 "$m" --count 24
since "$m" | grep -q "recipe replay: device [0-9]*: 24/24 made, 0 already cached, 0 failed, 0 left out.*: done"
rr=$?
since "$m" | grep -q "pipeline cache .*steam4301.vkpc this session: 0 listed at the start, 24 of them found, 0 new"
rf=$?
since "$m" | grep -q "recipe game side: device [0-9]*: 24 creates, 24 in the recipe (24 made before the ask)"
rg=$?
[ "$rr" = 0 ] && [ "$rf" = 0 ] && [ "$rg" = 0 ] && grep -q "OK: 24" $work/app-4301.log
step $? "replay hits the cache: $(since "$m" | grep -o 'this session: [^;]*' | head -1) ($(grep -o 'mean [0-9.]* ms' $work/app-4301.log))"
setenv "VKBRIDGE_RECIPE=2"
cold 4301
m=$(mark)
SteamAppId=4301 "$out/recipe_check" --count 24 >$work/2b.log 2>&1
since "$m" | grep -q "pipeline cache .*steam4301.vkpc this session: 0 listed at the start, 0 of them found, 24 new" && ! since "$m" | grep -q "recipe replay:" &&
    since "$m" | grep -q "recipe: device [0-9]*: .*replay off (VKBRIDGE_RECIPE=2: record only)"
step $? "record only (=2), cold: no replay, $(since "$m" | grep -o 'this session: [^;]*' | head -1)"
setenv "VKBRIDGE_RECIPE=1"
m=$(mark)
run_after_replay 4301 "$m" --count 24
since "$m" | grep -q "recipe: device [0-9]*: .*replay off (all 24 already in the cache)" && ! since "$m" | grep -q "recipe replay:" &&
    since "$m" | grep -q "this session: 24 listed at the start, 24 of them found, 0 new"
step $? "warm third session: replay not started (all 24 in the cache by the done list), the game finds all 24"
# the done list removed (a cache from before the recipe): the replay makes the objects, finds every pipeline in the cache, compiles none
rm -f "$cache"/*-steam4301.vkpc.rcpdone "$cache"/*-steam4301.vkpc.*.rcpdone  # per engine fingerprint since 11-29
m=$(mark)
run_after_replay 4301 "$m" --count 24
since "$m" | grep -q "recipe replay: device [0-9]*: 0/24 made, 24 already cached, 0 failed.*: done" &&
    since "$m" | grep -q "this session: 24 listed at the start, 24 of them found, 0 new"
step $? "warm, no done list: $(since "$m" | grep -o 'recipe replay: device [0-9]*: [^,]*, [^,]*, [^,]*, [^,]*, [^,]*' | tail -1)"

# 3 memory pressure: low after 5 compiles, and low from the start
SteamAppId=4304 "$out/recipe_check" --count 30 >$work/3r.log 2>&1 # record 30
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_LOWMEM_AFTER=5"
cold 4304
m=$(mark)
run_after_replay 4304 "$m" --count 30
since "$m" | grep -q "recipe replay: device [0-9]*: 5/30 made.*: stopped (memory low)" && grep -q "OK: 30" $work/app-4304.log &&
    since "$m" | grep -q "this session: 0 listed at the start, 5 of them found, 25 new"
step $? "memory low after 5 compiles: replay stopped, the game made all 30 ($(since "$m" | grep -o 'this session: [^;]*' | head -1))"
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_LOWMEM_AFTER=0"
cold 4304
m=$(mark)
run_after_replay 4304 "$m" --count 30
since "$m" | grep -q "recipe replay: device [0-9]*: 0/30 made.*: stopped (memory low)" && grep -q "OK: 30" $work/app-4304.log
step $? "memory low from the start: nothing compiled, the game made all 30"

# 4 torn file: a killed game, then the tail torn mid-record
setenv "VKBRIDGE_RECIPE=1"
SteamAppId=4305 "$out/recipe_check" --count 10 --no-destroy >$work/4a.log 2>&1
sleep 1
s=$(fsize "$(rcp 4305)")
[ "$s" -gt 100 ] && truncate -s $((s - 7)) "$(rcp 4305)"
cold 4305
m=$(mark)
run_after_replay 4305 "$m" --count 10
since "$m" | grep -q "recipe: device [0-9]*: .*steam4305-[0-9a-f-]*.vkrcp: [0-9]* records (9 pipelines, .*a torn tail of [0-9]* bytes cut" &&
    since "$m" | grep -q "recipe replay: device [0-9]*: 9/9 made.*: done" &&
    since "$m" | grep -q "recipe game side: device [0-9]*: 10 creates, 9 in the recipe (9 made before the ask), 1 not in it; recorded +1 records" &&
    grep -q "OK: 10" $work/app-4305.log
step $? "torn file ($s bytes, 7 cut from the end, killed game before): cut, 9 replayed, the lost one recorded again"

# 6 the game compiling while the replay runs (no wait): every pipeline made once by one of them, the replay yields, ends
setenv "VKBRIDGE_RECIPE=1"
SteamAppId=4306 "$out/recipe_check" --count 60 >$work/6r.log 2>&1 # record 60
cold 4306
m=$(mark)
SteamAppId=4306 "$out/recipe_check" --count 60 >$work/6.log 2>&1
for _ in $(seq 100); do since "$m" | grep -q "recipe replay: device [0-9]*: .*: \(done\|stopped\)" && break; sleep 0.1; done
c=$(since "$m" | grep -o "this session: 0 listed at the start, [0-9]* of them found, [0-9]* new" | head -1)
f=$(echo "$c" | awk '{print $8}'); nw=$(echo "$c" | awk '{print $12}')
grep -q "OK: 60" $work/6.log && [ -n "$f" ] && [ $((f + nw)) = 60 ] && since "$m" | grep -q "recipe replay: device [0-9]*: .*: \(done\|stopped (the device goes)\)"
step $? "game and replay at once: $c; $(since "$m" | grep -o 'recipe replay: device [0-9]*: [0-9]*/[0-9]* made, [0-9]* already cached' | tail -1)"

setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_RECIPE_YIELD=0"
cold 4306
m=$(mark)
SteamAppId=4306 "$out/recipe_check" --count 60 >$work/6y.log 2>&1
for _ in $(seq 100); do since "$m" | grep -q "recipe replay: device [0-9]*: .*: \(done\|stopped\)" && break; sleep 0.1; done
c=$(since "$m" | grep -o "this session: 0 listed at the start, [0-9]* of them found, [0-9]* new" | head -1)
f=$(echo "$c" | awk '{print $8}'); nw=$(echo "$c" | awk '{print $12}')
grep -q "OK: 60" $work/6y.log && [ -n "$f" ] && [ $((f + nw)) = 60 ] && since "$m" | grep -q "replay on (.*beside the game's compiles (VKBRIDGE_RECIPE_YIELD=0)"
step $? "the same with VKBRIDGE_RECIPE_YIELD=0 (beside the game): $c; $(since "$m" | grep -o 'recipe replay: device [0-9]*: [0-9]*/[0-9]* made' | tail -1)"

# 7 inline code (VkShaderModuleCreateInfo in the stage, maintenance5: DXVK's way), dynamic rendering: recorded once, replayed hits
setenv "VKBRIDGE_RECIPE=1"
SteamAppId=4307 "$out/recipe_check" --inline --count 24 >$work/7r.log 2>&1
s7=$(fsize "$(rcp 4307)")
cold 4307
m=$(mark)
run_after_replay 4307 "$m" --inline --count 24
grep -q "OK: 24" $work/7r.log && since "$m" | grep -q "recipe replay: device [0-9]*: 24/24 made, 0 already cached, 0 failed, 0 left out.*: done" &&
    since "$m" | grep -q "this session: 0 listed at the start, 24 of them found, 0 new"
step $? "inline code + dynamic rendering: $s7 bytes for 24 pipelines, replay: $(since "$m" | grep -o 'this session: [^;(]*' | head -1)"

# 6 two engines in one game (G720 tablet Overwatch 11-29: devices of 3 engine fingerprints on one steam<id>.vkrcp; a device of another
#   fingerprint set the file aside while the game's device kept writing into the set-aside one): each engine its own file,
#   the game's recipe whole at the next start
setenv "VKBRIDGE_RECIPE=1"
m=$(mark)
go6=$work/go6
SteamAppId=4308 "$out/recipe_check" --engine DXVK --count 24 --hold-ms 3000 >$work/6a.log 2>&1 &
a6=$!
for _ in $(seq 100); do since "$m" | grep -q "recipe: device" && break; sleep 0.05; done
SteamAppId=4308 "$out/recipe_check" --engine other --first 500 --count 8 >$work/6b.log 2>&1
wait $a6
m=$(mark)
SteamAppId=4308 "$out/recipe_check" --engine DXVK --count 1 >$work/6c.log 2>&1
grep -q "OK: 24" $work/6a.log && grep -q "OK: 8" $work/6b.log && [ "$(rcpn 4308)" = 2 ] &&
    since "$m" | grep -q "recipe: device [0-9]*: .*: [0-9]* records (24 pipelines"
step $? "two engines: $(rcpn 4308) files; the game engine's next start: $(since "$m" | grep -o 'records ([0-9]* pipelines' | head -1)"

# 7 two devices of one engine at once (G720 tablet Overwatch devices 95 + 104): one records, the other reads only; no torn record
m=$(mark)
SteamAppId=4309 "$out/recipe_check" --engine DXVK --inline --count 120 --hold-ms 2500 >$work/7a.log 2>&1 &
a7=$!
for _ in $(seq 100); do since "$m" | grep -q "recipe: device" && break; sleep 0.05; done
SteamAppId=4309 "$out/recipe_check" --engine DXVK --inline --first 1000 --count 120 >$work/7b.log 2>&1
wait $a7
m2=$(mark)
SteamAppId=4309 "$out/recipe_check" --engine DXVK --count 1 >$work/7c.log 2>&1
since "$m" | grep -q "read only (device [0-9]* records this file)" && ! since "$m2" | grep -q "torn tail" &&
    since "$m2" | grep -q "recipe: device [0-9]*: .*: [0-9]* records (120 pipelines"
step $? "one engine, two devices at once: $(since "$m" | grep -o 'read only ([^)]*)' | head -1); next start $(since "$m2" | grep -o 'records ([0-9]* pipelines[^,]*' | head -1)"

# 8 a recipe is the GPU's it was recorded on (Overwatch 12-01, a Mali-G925 tablet: the 0.5.7 seed recorded on the G720
#   matched 0 of 346 creates and its replay of 2879 useless pipelines only cost CPU and memory). VKBRIDGE_TEST_RECIPE_GPU
#   stands in for the GPU's vendor-device; VKBRIDGE_TEST_RECIPE_SEED=<gpu>:<translator>:<offset>:<24-byte record header hex> for the
#   shipped seed's signature (its last record where it lies). A file named without a GPU (before 12-01) is the shipped seed
#   when it carries that signature: used only on the seed's GPU; else it is this device's own recording: taken as its GPU's.
gpuf() { ls "$cache"/steam"$1"-*-"$2".vkrcp 2>/dev/null | head -1; }
legacy() { # the file 4310/4311 recorded, under the name a build before 12-01 gave it: steam<id>-<fp>.vkrcp
    local f; f=$(ls "$cache"/steam"$1"-*.vkrcp | head -1)
    local fp; fp=$(basename "$f" | sed -E 's/^steam[0-9]+-([0-9a-f]{16}).*/\1/')
    [ "$f" = "$cache/steam$1-$fp.vkrcp" ] || mv "$f" "$cache/steam$1-$fp.vkrcp"
    echo "$cache/steam$1-$fp.vkrcp"
}
lastrec() { python3 -c '
import struct,sys
d=open(sys.argv[1],"rb").read(); o=16; last=None
while o+24<=len(d):
    k,l,i,c=struct.unpack_from("<IIQQ",d,o); last=o; o+=24+((l+7)&~7)
print("%d:%s"%(last,d[last:last+24].hex()))' "$1"; }
G720=13b5-c8700000 G925=13b5-d8300010
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_GPU=$G720"
SteamAppId=4310 "$out/recipe_check" --count 24 >$work/8r.log 2>&1   # the 'seed', recorded on the G720
L=$(legacy 4310)
seed="$G720:0:$(lastrec "$L")"
md0=$(md5sum <"$L")
# 8a the seed on a G925: not replayed, not written into; the G925 records a file of its own
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_GPU=$G925" "VKBRIDGE_TEST_RECIPE_SEED=$seed"
cold 4310
m=$(mark)
run_after_replay 4310 "$m" --count 24
! since "$m" | grep -q "recipe replay:" && [ "$(md5sum <"$L")" = "$md0" ] && [ -f "$(gpuf 4310 $G925)" ] &&
    since "$m" | grep -q "recipe: device [0-9]*: .*steam4310-[0-9a-f]*-$G925.vkrcp: .*recorded on another GPU" &&
    since "$m" | grep -q "recipe game side: device [0-9]*: 24 creates, 0 in the recipe .*recorded +[0-9]* records" && grep -q "OK: 24" $work/app-4310.log
step $? "the G720 seed on a G925: no replay, seed file unchanged, own file $(basename "$(gpuf 4310 $G925)")"
# 8b the G925's second start: its own recipe replays
cold 4310
m=$(mark)
run_after_replay 4310 "$m" --count 24
since "$m" | grep -q "recipe replay: device [0-9]*: 24/24 made.*: done" && [ "$(md5sum <"$L")" = "$md0" ]
step $? "the G925's second start: its own file replays ($(since "$m" | grep -o 'recipe replay: device [0-9]*: [0-9]*/[0-9]* made' | tail -1))"
# 8c the seed on its own GPU: taken as the G720's file (renamed), replayed as before
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_GPU=$G720" "VKBRIDGE_TEST_RECIPE_SEED=$seed"
cold 4310
m=$(mark)
run_after_replay 4310 "$m" --count 24
[ ! -f "$L" ] && [ "$(md5sum <"$(gpuf 4310 $G720)")" = "$md0" ] && since "$m" | grep -q "recipe replay: device [0-9]*: 24/24 made.*: done" &&
    since "$m" | grep -q "recipe game side: device [0-9]*: 24 creates, 24 in the recipe (24 made before the ask)"
step $? "the G720 seed on the G720: taken as $(basename "$(gpuf 4310 $G720)"), replayed 24/24 as before"
# 8d an old file that is not the seed (a player's own recording, e.g. a G925 MC11 before the seed): kept as this GPU's
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_GPU=$G925"
SteamAppId=4311 "$out/recipe_check" --first 300 --count 24 >$work/8d.log 2>&1
L2=$(legacy 4311)
md2=$(md5sum <"$L2")
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_GPU=$G925" "VKBRIDGE_TEST_RECIPE_SEED=$seed"
cold 4311
m=$(mark)
run_after_replay 4311 "$m" --first 300 --count 24
[ ! -f "$L2" ] && [ "$(md5sum <"$(gpuf 4311 $G925)")" = "$md2" ] && since "$m" | grep -q "recipe replay: device [0-9]*: 24/24 made.*: done"
step $? "an old file of this device's own recording: kept as $(basename "$(gpuf 4311 $G925)"), replayed 24/24"

# 9 a recipe is the translator build's it was recorded with (12-01: the G925 tablet's DXVK 3.2-nightly made other SPIR-V for every
#   shader than the seed's Proton DXVK 3.1.1, one engine version, one fp): the client hashes $WINEPREFIX's system32
#   d3d11.dll + dxgi.dll (tools/recipe_xlid.py, the same hash) and the fp takes it in
mkpfx() { mkdir -p "$work/$1/drive_c/windows/system32"; printf 'd3d11 %s' "$1" >"$work/$1/drive_c/windows/system32/d3d11.dll"; printf 'dxgi' >"$work/$1/drive_c/windows/system32/dxgi.dll"; }
mkpfx pfxA; mkpfx pfxB
xlA=$(python3 ../tools/recipe_xlid.py "$work/pfxA/drive_c/windows/system32/d3d11.dll" "$work/pfxA/drive_c/windows/system32/dxgi.dll")
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_GPU=$G720"
m=$(mark)
WINEPREFIX=$work/pfxA SteamAppId=4320 "$out/recipe_check" --engine DXVK --count 24 >$work/9a.log 2>&1
since "$m" | grep -q "recipe: device [0-9]*: .*steam4320-.*translator $xlA" && grep -q "OK: 24" $work/9a.log
step $? "the client's translator id = recipe_xlid.py's ($xlA)"
cold 4320
m=$(mark)
export WINEPREFIX=$work/pfxB
run_after_replay 4320 "$m" --engine DXVK --count 24
unset WINEPREFIX
! since "$m" | grep -q "recipe replay:" && [ "$(rcpn 4320)" = 2 ] &&
    since "$m" | grep -q "recipe game side: device [0-9]*: 24 creates, 0 in the recipe .*recorded +[0-9]* records"
step $? "another DXVK build on the same GPU: no replay, a file of its own ($(rcpn 4320) files)"
cold 4320
m=$(mark)
export WINEPREFIX=$work/pfxA
run_after_replay 4320 "$m" --engine DXVK --count 24
unset WINEPREFIX
since "$m" | grep -q "recipe replay: device [0-9]*: 24/24 made.*: done"
step $? "the first build again: its own file replays ($(since "$m" | grep -o 'recipe replay: device [0-9]*: [0-9]*/[0-9]* made' | tail -1))"
# 9d the old-named seed: taken only with its translator build (on its GPU)
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_GPU=$G720"
SteamAppId=4321 "$out/recipe_check" --engine DXVK --count 24 >$work/9d.log 2>&1   # no prefix: the fp of the engine alone = the old name
L3=$(legacy 4321)
seed3="$G720:$xlA:$(lastrec "$L3")"
md3=$(md5sum <"$L3")
setenv "VKBRIDGE_RECIPE=1" "VKBRIDGE_TEST_RECIPE_GPU=$G720" "VKBRIDGE_TEST_RECIPE_SEED=$seed3"
cold 4321
m=$(mark)
export WINEPREFIX=$work/pfxB
run_after_replay 4321 "$m" --engine DXVK --count 24
unset WINEPREFIX
! since "$m" | grep -q "recipe replay:" && [ "$(md5sum <"$L3")" = "$md3" ] && since "$m" | grep -q "recorded with another translator build"
step $? "the seed under another DXVK build: not used, left as it is"
cold 4321
m=$(mark)
export WINEPREFIX=$work/pfxA
run_after_replay 4321 "$m" --engine DXVK --count 24
unset WINEPREFIX
[ ! -f "$L3" ] && since "$m" | grep -q "recipe replay: device [0-9]*: 24/24 made.*: done" && since "$m" | grep -q "taken from steam4321-.*(the seed of this GPU and translator build)"
step $? "the seed under its own DXVK build: taken, replayed 24/24"
m=$(mark)
export WINEPREFIX=$work/pfxA
run_after_replay 4321 "$m" --engine DXVK --count 24
unset WINEPREFIX
since "$m" | grep -q "recipe: device [0-9]*: .*replay off (all 24 already in the cache)" && ! since "$m" | grep -q "recipe replay:"
step $? "the taken seed's next start: warm (replay off, the done list came with it)"

# 5 the recording's cost on the game's thread
us=$(grep -o "recording [0-9.]* us per create" "$log" | head -1 | grep -o "[0-9.]*" | head -1)
maxus=${VKBRIDGE_TEST_RECIPE_MAX_US:-300}
[ -n "$us" ] && awk -v u="$us" -v m="$maxus" 'BEGIN{exit !(u < m)}'
step $? "recording cost on the game's thread: ${us:-?} us per create (first session; limit $maxus)"

if ! kill -0 $srv 2>/dev/null; then echo "  FAIL the server died"; fails=$((fails+1)); fi
grep -E "AddressSanitizer|runtime error" "$log" | head -3
if [ "$fails" = 0 ]; then echo "OK: recipe_test (record once, replay hits the cache, memory stop, torn file, cost)"; exit 0; fi
echo "FAILED: $fails step(s) (KEEP=1 keeps $work)"
exit 1
