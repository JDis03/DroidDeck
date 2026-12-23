#!/bin/bash
# Row 227 (a HUAWEI P40 Pro, Kirin 990 Mali-G76 r18p0, Vulkan 1.1.97; two players' logs): gamescope's first
# vkQueueSubmit after its compute pipelines were built came back VK_ERROR_DEVICE_LOST, every start. Just before it
# the server said (that player's vkbridge-server.log) "the driver refuses a LINEAR image of format 44 with usage 0xd;
# image made with usage 0x5": the dma-buf-over-AHardwareBuffer path (server_dmabuf_ahb.c linear_usages) makes
# gamescope's LINEAR BGRA8 images WITHOUT the storage usage gamescope asked for, and gamescope's compute composite
# then writes them as storage images - outside the spec, on a driver that may fault on it.
# This checks gamescope's real sequence through the bridge: the LINEAR-modifier queries, the image made with the
# modifier list {LINEAR}, a storage view of it, one compute dispatch writing it, the submit, the texels read back
# through the dma-buf and through the explicit LINEAR import (gsexport_check composite). On the host: lavapipe,
# the r18-r19 Mali profile, the driver's dma-buf memory imitated missing (dmabufext: the AHB path, as on Kirin) and
# r18p0's refusal of LINEAR storage images imitated (linearstorage, server_emu.c). With a Khronos validation layer
# on the host (VKB_VALIDATION_LAYER=<.so>, or the system's / Steam's copy) the server runs under it, so the driver
# calls the bridge makes are checked against the spec (the client's own calls are valid: it asked 0xd);
# VKB_NO_VALIDATION=1 runs without it.
#   1  no refusal (imitated Kirin with LINEAR storage taken): the composite's green read back both ways,
#      no usage reduced, no validation error on the storage write (the control: the test itself is right)
#   2  the refusal imitated (row 227's driver): the same sequence must work as on a driver that takes 0xd -
#      the submit finishes, green read back both ways, no validation error naming a storage use of an image
#      made without STORAGE. RED on today's bridge (expected): the image is made with 0x5/0x7.
# Huawei's Maleoon 910 (GitHub #95, the reporter's probes on driver V100R001C10B221): B8G8R8A8 has no STORAGE at LINEAR
# or OPTIMAL tiling (R8G8B8A8 has), and the dma-buf-over-AHB path runs LINEAR-only there (its start's check read
# OPTIMAL back as 0). gamescope's output image (B8G8R8A8, 0xd) is then made 0x5, the OPTIMAL twin is refused too
# ('export twin: ... no twin ...; the image is made without storage') and the composite writes an image without the
# storage usage: on that phone the exported frames stayed all zero. Imitated: bgrastorage (server_emu.c) +
# VKBRIDGE_TEST_DAB_WRONG=optimal; the composite writes blue (gsexport_check composite blue) so a byte-order swap
# shows (green reads the same either way). lavapipe writes an image without STORAGE anyway, so the host shows the
# gate (no storage-capable image for the composite) and the byte order, not the zeros themselves.
#   3  imitated Maleoon 910: the image gets a storage-capable twin (R8G8B8A8, OPTIMAL), the composite's blue read back
#      in B8G8R8A8 order through the dma-buf and through the explicit LINEAR import; no 'made without storage' line.
#      RED on the bridge before the fix: no twin, the image made without storage.
#   4  the same with VKBRIDGE_EXPORT_TWIN_RGBA=0: the switch gives today's behaviour back (no twin, the line says so)
#   5  r18p0 (step 2's driver) with the blue composite: its B8G8R8A8 twin unchanged, blue in the right order
#      (the twin that existed before is not touched by the fix)
# Prints one line per step and "OK: ..." / "FAILED: ..." last. VKB_OUT: the build to test.
cd "$(dirname "$0")"
[ "${VKB_MALI_PROFILE_CUR:-off}" = r18-r19 ] || VKB_MALI_PROFILE=r18-r19 . ./mali_profile.sh >/dev/null || exit 1
out=${VKB_OUT:-$PWD/out}
chk=$out/gsexport_check
work=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-capcheck-$$.sock
host_icd=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json}
case $host_icd in *lvp*) pages=${VKB_DAB_PAGES:-memfd} ;; *) pages=${VKB_DAB_PAGES:-driver} ;; esac
# the validation layer, where the host has one (none is installed by the suite)
vl=${VKB_VALIDATION_LAYER:-}
if [ -z "$vl" ] && [ -z "$VKB_NO_VALIDATION" ]; then
  for f in /usr/lib/x86_64-linux-gnu/libVkLayer_khronos_validation.so /usr/lib/libVkLayer_khronos_validation.so \
           "$HOME/.local/share/Steam/ubuntu12_64/libVkLayer_khronos_validation.so"; do
    [ -f "$f" ] && { vl=$f; break; }
  done
fi
vlenv=()
if [ -n "$vl" ]; then
  mkdir -p "$work/vl"
  printf '{"file_format_version":"1.2.0","layer":{"name":"VK_LAYER_KHRONOS_validation","type":"GLOBAL","library_path":"%s","api_version":"1.3.250","implementation_version":"1","description":"Khronos validation"}}\n' "$vl" >"$work/vl/VkLayer_khronos_validation.json"
  vlenv=(VK_LAYER_PATH=$work/vl VK_ADD_LAYER_PATH=$work/vl VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LOADER_LAYERS_ENABLE=VK_LAYER_KHRONOS_validation)
fi
srv=
log=
err=
stop() { [ -n "$srv" ] && kill $srv 2>/dev/null && wait $srv 2>/dev/null; srv=; }
start() { # start <name> [env...]: a server of its own, log $log, its stderr (the validation layer's) $err
  local d=$work/$1
  shift
  stop
  rm -f "$sock"
  mkdir -p "$d/c"
  log=$d/vkbridge-server.log
  err=$d/server-stderr.log
  : > "$log"
  env -u VKBRIDGE_FAKE_MISSING -u VKBRIDGE_DMABUF_VIA_AHB -u VKBRIDGE_TEST_EXPORT_PAGES -u VKBRIDGE_TEST_DAB_WRONG VKBRIDGE_PROBE=0 \
      VKBRIDGE_PROBE_BUDGET_S=0 "${vlenv[@]}" "$@" VK_DRIVER_FILES=$host_icd VK_ICD_FILENAMES= \
      "$out/vkbridge-server" --socket "$sock" --log "$log" --cache-dir "$d/c" >"$err" 2>&1 &
  srv=$!
  for _ in $(seq 300); do [ -S "$sock" ] && break; kill -0 $srv 2>/dev/null || break; sleep 0.05; done
}
trap 'stop; rm -f "$sock"; [ -n "$KEEP" ] && echo "kept $work" || rm -rf "$work"' EXIT
export VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES=
unset VKBRIDGE_HIDE_EXTS VKBRIDGE_MAX_API VKBRIDGE_FAKE_MISSING VKBRIDGE_MODE
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); [ -n "$3" ] && sed 's/^/       /' "$3"; fi; }
# validation errors about a storage use of an image (view) made without VK_IMAGE_USAGE_STORAGE_BIT
storage_vuids() { grep -o 'VUID-[A-Za-z0-9_-]*' "$err" 2>/dev/null | grep -E 'WriteDescriptorSet-descriptorType-00339|ImageView.*usage|vkCmdDispatch.*(storage|Storage)|02691|04441' | sort | uniq -c | tr '\n' ' '; }
vl_note() { if [ -n "$vl" ]; then echo "validation layer on: $(grep -c 'Validation Error' "$err") error(s) in all, storage-usage ones: [$(storage_vuids)]"; else echo "no validation layer on this host"; fi; }
run() { # run <name> [colour]: gsexport_check composite [blue], its output in $work/<name>.log
  rm -f "$work/$1-client.log"
  VKBRIDGE_CLIENT_LOG=$work/$1-client.log timeout 120 "$chk" composite $2 >"$work/$1.log" 2>&1
  rc=$?
}

# 1 the control
start taken VKBRIDGE_FAKE_MISSING=dmabufext VKBRIDGE_TEST_EXPORT_PAGES=$pages
run taken
[ $rc = 0 ] && grep -q '^OK:' "$work/taken.log" && grep -q "dma-buf over AHardwareBuffer: on" "$log" &&
  ! grep -q "the driver refuses a LINEAR image" "$log" && [ -z "$(storage_vuids)" ] && ! grep -q "vkbridge-server E" "$log"
step $? "1 imitated Kirin, LINEAR storage taken: the composite's green read back, nothing reduced ($(tail -1 "$work/taken.log"); $(vl_note))" "$work/taken.log"

# 2 row 227's driver
start refused VKBRIDGE_FAKE_MISSING=dmabufext,linearstorage VKBRIDGE_TEST_EXPORT_PAGES=$pages
run refused
red=$(grep -c '^FAIL' "$work/refused.log")
reduced=$(grep -o 'the driver refuses a LINEAR image of format 44 with usage 0x[0-9a-f]*; [a-z ]* with usage 0x[0-9a-f]*' "$log" | sort -u | tr '\n' ';')
grep -q "imitating r18p0's refusal of LINEAR images with storage usage" "$log"
imitated=$?
contained=$(grep -m1 -o 'CONTAINED driver crash: signal [0-9]* ([^)]*) in [A-Za-z0-9]*' "$log")
lost=$(grep -m1 -o '^FAIL [0-9x]* composite: the clear + storage write submitted and finished: .*' "$work/refused.log")
[ $imitated = 0 ] && [ $rc = 0 ] && grep -q '^OK:' "$work/refused.log" && [ -z "$(storage_vuids)" ] && ! grep -q "vkbridge-server E" "$log"
step $? "2 imitated r18p0 (no LINEAR storage): gamescope's composite into its LINEAR output image works as where the driver takes 0xd ($(tail -1 "$work/refused.log"); $red FAIL line(s); first: ${lost:-none}; server: ${reduced:-no usage reduced}; ${contained:-no contained driver crash}; $(vl_note))" "$work/refused.log"
if [ $fails != 0 ] && [ -n "$vl" ]; then
  echo "       first storage-usage validation message(s) of the last server:"
  grep -m3 -E 'WriteDescriptorSet-descriptorType-00339|02691|04441' "$err" | cut -c1-600 | sed 's/^/       /'
fi

# 3 Huawei's Maleoon 910 (GitHub #95)
maleoon="VKBRIDGE_FAKE_MISSING=dmabufext,bgrastorage VKBRIDGE_TEST_EXPORT_PAGES=$pages VKBRIDGE_TEST_DAB_WRONG=optimal"
start maleoon $maleoon
run maleoon blue
nostore=$(grep -m1 -o 'export twin: [^;]*no twin[^;]*\|the image stays without storage' "$log")
twin=$(grep -m1 -o 'export twin: image [0-9a-f]* (format 44 [0-9x]*): B8G8R8A8 has no storage[^;]*' "$log")
grep -q "imitating the Maleoon 910's B8G8R8A8 without storage" "$log" && grep -q "on, LINEAR only" "$log"
imitated=$?
[ $imitated = 0 ] && [ $rc = 0 ] && grep -q '^OK:' "$work/maleoon.log" && [ -z "$nostore" ] && [ -n "$twin" ] && ! grep -q "vkbridge-server E" "$log"
step $? "3 imitated Maleoon 910 (no B8G8R8A8 storage, LINEAR only): a storage-capable twin, the composite's blue in B8G8R8A8 order ($(tail -1 "$work/maleoon.log"); $(grep -c '^FAIL' "$work/maleoon.log") FAIL line(s); twin: ${twin:-none}; ${nostore:-no 'without storage' line})" "$work/maleoon.log"

# 4 the switch off
start maleoonoff $maleoon VKBRIDGE_EXPORT_TWIN_RGBA=0
run maleoonoff blue
grep -q 'export twin: format 44 usage 0x[0-9a-f]*: no twin' "$log" && ! grep -q 'B8G8R8A8 has no storage' "$log"
step $? "4 imitated Maleoon 910, VKBRIDGE_EXPORT_TWIN_RGBA=0: as before the fix (no twin, the image made without storage; $(tail -1 "$work/maleoonoff.log"))" "$log"

# 5 r18p0's twin with the blue composite
start refusedblue VKBRIDGE_FAKE_MISSING=dmabufext,linearstorage VKBRIDGE_TEST_EXPORT_PAGES=$pages
run refusedblue blue
[ $rc = 0 ] && grep -q '^OK:' "$work/refusedblue.log" && grep -q 'export twin: image [0-9a-f]* (format 44 [0-9x]*): the driver refuses LINEAR' "$log" &&
  ! grep -q 'B8G8R8A8 has no storage' "$log" && ! grep -q "vkbridge-server E" "$log"
step $? "5 imitated r18p0, blue composite: its B8G8R8A8 twin as before, blue in the right order ($(tail -1 "$work/refusedblue.log"))" "$work/refusedblue.log"
stop
if [ $fails = 0 ]; then echo "OK: $steps steps"; else echo "FAILED: $fails of $steps steps"; exit 1; fi
