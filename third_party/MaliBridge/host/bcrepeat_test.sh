#!/bin/bash
# BC uploads of the same source again (server_emu_bcn.c's source repeat count): a fighting game reloading the same
# characters at each fight start (a player's Naruto Storm Connections: ~120-130 Mtex converted at the first
# load and again at a later fight start) converts the same BC data again; the session's 'BC conversions, so far' line
# says how much of it was the same source as an earlier upload (sampled bytes of the source at submit), so a reuse
# cache can be decided on players' logs. Server on lavapipe (it reads mapped memory), BC emulated (VKBRIDGE_FAKE_MISSING=bc).
#   1  tests/bcupload_check --frames 3 --repeat: frames 2 and 3 upload frame 1's contents again into new images:
#      'same source as an earlier upload' copies == the client's own exact count (bc_dup_copies: format, extent, level and every
#      byte equal), which is >= 2/3 of its BC copies (tiny levels of different textures can also be equal: one 8-byte block)
#   2  the same without --repeat (every texture its own contents): the server's count == the client's exact count, < 5 % of copies
#   4  the same --repeat run with the G720's / G1's memory types imitated (VKBRIDGE_FAKE_MISSING ...,g720mem: the host-visible
#      type games stage in is cached and NOT coherent, as on the S10+'s G720 and a player's G1): the count still equals the client's
#      exact count (a test77pre run on the S10+ said 'not readable 4195' of 4195 when only coherent memory was read)
#   5  non-coherent invalidates: the --repeat run on RADV with the G720's types imitated and the dma-buf strategy
#      (VKBRIDGE_MEMORY=dmabuf: the server's own driver mapping, as dmaheap on the S10+ / a G1; lavapipe's hostptr view is
#      not the driver's mapping and counts 'skipped', step 4) invalidated the sampled ranges before reading them
#      ('non-coherent: N invalidates' N > 0, failed 0, skipped 0, count still = the client's exact count), and step 1's run
#      on lavapipe's own coherent types invalidated nothing (N = 0: no driver call added where memory is coherent). The
#      host cannot show a stale read (desktop memory is coherent underneath): this proves the call is made, aligned and
#      accepted; the device run shows the bytes. Only spec-valid calls on RADV. SKIP (= not run, counted as a failure to
#      prove) without a RADV ICD.
#   6  the default 1-in-4 shape sample (v3, no VKBRIDGE_BC_SRC_SAMPLE): sources outside it > 0, sampled > 0, the sampled set's
#      repeat ratio (same / sampled copies) within 0.15 of the client's exact duplicate ratio, the sampled set's Mtex and the
#      per-submit budget on the line (steps 1, 2, 4, 5 sample every shape: VKBRIDGE_BC_SRC_SAMPLE=1, exact counts)
#   3  the count is on the line at all (the line's other fields unchanged: 'BC conversions, so far: N copies')
# Prints one line per step and "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}
icd=${VKB_CLIENT_ICD:-$out/vkbridge_icd.json}
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-bcrep-$$.sock
srv=; fails=0
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
trap 'stop; rm -f "$sock"; if [ -n "${VKB_KEEP:-}" ]; then echo "kept: $work"; else rm -rf "$work"; fi' EXIT
run() { # run <name> [bcupload args...]: $slog $clog
  local name=$1; shift
  stop; rm -f "$sock"; mkdir -p "$work/c-$name"
  slog=$work/$name.server.log; clog=$work/$name.out
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_BC_FAST -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_PROBE_BUDGET_S=0 VKBRIDGE_FAKE_MISSING=${MISSING:-bc} \
      VK_DRIVER_FILES=${SRV_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= ${SRV_ENV:-} ${SAMPLE_ENV-VKBRIDGE_BC_SRC_SAMPLE=1} \
      "$out/vkbridge-server" --socket "$sock" --log "$slog" --cache-dir "$work/c-$name" >/dev/null 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
  timeout 300 env -u WAYLAND_DISPLAY -u DISPLAY VKBRIDGE_SOCKET="$sock" VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES= \
    "$out/bcupload_check" --count 40 --size 64 --frames 3 "$@" >"$clog" 2>&1
  for _ in $(seq 200); do grep -q "BC conversions, so far" "$slog" && break; sleep 0.05; done
  stop
}
same_of() { grep -o "same source as an earlier upload [^:]*: [0-9]* copies" "$1" | tail -1 | grep -o "[0-9]* copies" | grep -o "^[0-9]*"; }
copies_of() { grep -o "bc_copies=[0-9]*" "$1" | head -1 | cut -d= -f2; }
dups_of() { grep -o "bc_dup_copies=[0-9]*" "$1" | head -1 | cut -d= -f2; }
step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }

inv_of() { grep -o "non-coherent: [0-9]* sampled without an invalidate (may be stale)" "$1" | tail -1; }
run rep --repeat
i1=$(inv_of "$slog")
s1=$(same_of "$slog"); c1=$(copies_of "$clog"); d1=$(dups_of "$clog"); l1=$(grep -o "BC conversions, so far: [0-9]* copies.*" "$slog" | tail -1 | cut -c1-60)
[ -n "$s1" ] && [ -n "$c1" ] && [ -n "$d1" ] && [ "$c1" -gt 0 ] && [ "$s1" = "$d1" ] && [ $((d1 * 3)) -ge $((c1 * 2)) ]
step $? "1 --repeat: same source ${s1:-?} copies, client's exact ${d1:-?}, of ${c1:-?} BC copies (want equal, >= 2/3)"
[ -n "$l1" ]; step $? "3 the line: ${l1:-no 'BC conversions, so far' line}"
run fresh
s2=$(same_of "$slog"); c2=$(copies_of "$clog"); d2=$(dups_of "$clog")
[ -n "$s2" ] && [ -n "$d2" ] && [ -n "$c2" ] && [ "$c2" -gt 0 ] && [ "$s2" = "$d2" ] && [ $((d2 * 20)) -lt "$c2" ]
step $? "2 own contents: same source ${s2:-?} copies, client's exact ${d2:-?}, of ${c2:-?} BC copies (want equal, < 5 %)"
MISSING=bc,g720mem run g720 --repeat
s4=$(same_of "$slog"); d4=$(dups_of "$clog"); u4=$(grep -o "not readable [0-9]*" "$slog" | tail -1); i4=$(inv_of "$slog")
[ -n "$s4" ] && [ -n "$d4" ] && [ "$s4" = "$d4" ] && [ "$d4" -gt 0 ]
step $? "4 G720 memory types (cached, not coherent): same source ${s4:-?} copies, client's exact ${d4:-?} (want equal); ${u4:-?}"
radv=/usr/share/vulkan/icd.d/radeon_icd.json
if [ -f "$radv" ]; then
  MISSING=bc,g720mem SRV_ICD=$radv SRV_ENV=VKBRIDGE_MEMORY=dmabuf run g720dma --repeat
  s5=$(same_of "$slog"); d5=$(dups_of "$clog"); i5=$(inv_of "$slog")
  n1=$(echo "$i1" | grep -o "^non-coherent: [0-9]*" | grep -o "[0-9]*$"); n5=$(echo "$i5" | grep -o "^non-coherent: [0-9]*" | grep -o "[0-9]*$")
  [ -n "$n1" ] && [ "$n1" = 0 ] && [ -n "$n5" ] && [ "$n5" -gt 0 ] && [ -n "$s5" ] && [ "$s5" = "$d5" ] && [ "$d5" -gt 0 ]
  step $? "5 non-coherent memory sampled with plain reads, NO invalidate (an invalidate can discard a client's unflushed staging lines = corrupted uploads; flicker on test77b): g720 dma-buf on RADV '${i5:-none}' same ${s5:-?} = client ${d5:-?}; coherent '${i1:-none}' (want 0 invalidates everywhere, same = client)"
else
  echo "SKIP 5 invalidates: no RADV ICD ($radv)"; fails=$((fails+1))
fi
SAMPLE_ENV= run sampled --repeat
o6=$(grep -o "outside the shape sample [0-9]*" "$slog" | tail -1 | grep -o "[0-9]*$"); s6=$(same_of "$slog"); d6=$(dups_of "$clog"); c6=$(copies_of "$clog")
n6=$(grep -o "Mtex of [0-9]* sampled ([0-9.]* Mtex)" "$slog" | tail -1 | grep -o "of [0-9]*" | grep -o "[0-9]*")
b6=$(grep -c "per-submit 512 us budget" "$slog")
ok6=$(awk -v s="${s6:-0}" -v n="${n6:-0}" -v d="${d6:-0}" -v c="${c6:-1}" 'BEGIN{ if (n < 20) {print 0; exit} r=s/n; e=d/c; print ((r-e) < 0.15 && (e-r) < 0.15) ? 1 : 0 }')
[ -n "$o6" ] && [ "$o6" -gt 0 ] && [ "$ok6" = 1 ] && [ "$b6" -gt 0 ]
step $? "6 1-in-4 shape sample: outside ${o6:-?}, sampled ${n6:-?}, same ${s6:-?} (ratio vs client exact ${d6:-?}/${c6:-?}, want within 0.15), budget field ${b6:-0}"
# 7 code shape: nothing in the source repeat count (sr_*) can reach the driver's vkInvalidateMappedMemoryRanges
src=../server/server_emu_bcn.c
blk=$(awk '/^\/\* -+ source repeat count \(sr_\*\) \*\//{on=1} on&&/^\/\* -+ install \*\//{on=0} on' "$src")
nb=$(printf '%s' "$blk" | grep -c .); ni=$(printf '%s' "$blk" | grep -c "InvalidateMappedMemoryRanges\|->inval(\|x->inval")
[ "$nb" -gt 100 ] && [ "$ni" = 0 ]
step $? "7 code shape: sr_* block $nb lines, references to an invalidate: $ni (want > 100 lines read, 0 references)"
if [ $fails = 0 ]; then echo "OK: BC source repeats counted = the uploads exact duplicates (same contents again: >= 2/3; own contents: < 5 %)"; exit 0; else echo "FAILED: $fails step(s)"; exit 1; fi
