#!/bin/bash
# ThreadSanitizer check of the cube fold's switch-over (server_cubefold.c): a TSan server (make -C host TSAN=1, into out-tsan) on
# lavapipe; cubefold_check --race records command buffers on a second thread (its own connection, so its own server thread) while
# the first folded pipeline is made on the first. FAILED if a TSan report names server_cubefold.c or the dispatch table entries
# the fold hooks, or the check fails. Not part of run_tests.sh (needs the TSan build). The client side is the plain build (out).
cd "$(dirname "$0")"
tsan=$PWD/out-tsan out=$PWD/out
[ -x "$tsan/vkbridge-server" ] || { echo "FAILED: build first: make -C host TSAN=1 \$PWD/out-tsan/vkbridge-server"; exit 1; }
[ -x "$out/cubefold_check" ] || { echo "FAILED: build first: make -C host"; exit 1; }
logs=$(mktemp -d)
sock=${XDG_RUNTIME_DIR:-/tmp}/vkbridge-cftsan-$$.sock
TSAN_OPTIONS="log_path=$logs/t halt_on_error=0 history_size=4" VKBRIDGE_PROBE=0 VKBRIDGE_FAKE_MISSING=clip,cull,divisor \
  VK_DRIVER_FILES=${VKB_HOST_ICD:-/usr/share/vulkan/icd.d/lvp_icd.json} VK_ICD_FILENAMES= \
  setarch -R "$tsan/vkbridge-server" --socket "$sock" --log "$logs/vkbridge-server.log" --cache-dir "$logs/c" >"$logs/srv.out" 2>&1 &
srv=$!
trap 'kill $srv 2>/dev/null; rm -f "$sock"' EXIT
for _ in $(seq 100); do [ -S "$sock" ] && break; sleep 0.1; done
VKBRIDGE_SOCKET=$sock VK_DRIVER_FILES=$out/vkbridge_icd.json VK_ICD_FILENAMES= timeout 300 "$out/cubefold_check" --race >"$logs/check.log" 2>&1
rc=$?
sleep 1
kill $srv; wait $srv 2>/dev/null
folded=$(grep -c "cube fold: pipeline .* folded" "$logs/vkbridge-server.log")
hits=$(grep -l -E "server_cubefold\.c" "$logs"/t.* 2>/dev/null | wc -l)
if [ "$hits" != 0 ]; then
  grep -h -A12 "WARNING: ThreadSanitizer" $(grep -l -E "server_cubefold\.c" "$logs"/t.*) | grep -E "WARNING|#[0-3] " | head -24
  echo "FAILED: $hits TSan report file(s) name server_cubefold.c (reports in $logs)"; trap - EXIT; kill $srv 2>/dev/null; exit 1
fi
[ $rc = 0 ] || { tail -3 "$logs/check.log"; echo "FAILED: cubefold_check --race rc $rc (logs in $logs)"; exit 1; }
[ "$folded" -ge 1 ] || { echo "FAILED: nothing folded (logs in $logs)"; exit 1; }
other=$(grep -h 'SUMMARY: ThreadSanitizer' "$logs"/t.* 2>/dev/null | sort -u | wc -l)
loops=$(grep -o "[0-9]* command buffers recorded" "$logs/check.log")
rm -rf "$logs"
echo "OK: $folded pipeline(s) folded while a second thread recorded ($loops), no race naming server_cubefold.c ($other other report(s))"
