#!/bin/bash
# tools/check_diag_strings.py: the shipped server and client binaries carry the switches every player log depends on
# (VKBRIDGE_LATLOG, VKBRIDGE_STATS; the server also the latency log header). Real binaries pass; a copy of the server with
# 'VKBRIDGE_LATLOG' blanked must FAIL (the check is shown failing, not vacuous). Prints "OK: ..." / "FAILED: ..." last.
# (Idea from community PR #91, rebuilt on our own code.)
cd "$(dirname "$0")"
out=${VKB_OUT:-$PWD/out}; work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
fails=0; step() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails+1)); fi; }
python3 -I ../tools/check_diag_strings.py --server "$out/vkbridge-server" --client "$out/libvulkan_droidbridge.so" > "$work/a.txt" 2>&1
step $? "real host binaries pass: $(tail -1 "$work/a.txt")"
python3 -I - "$out/vkbridge-server" "$work/srv-stripped" <<'PY'
import sys
b = open(sys.argv[1], 'rb').read()
open(sys.argv[2], 'wb').write(b.replace(b'VKBRIDGE_LATLOG', b'XKBRIDGE_LATLOG'))
PY
python3 -I ../tools/check_diag_strings.py --server "$work/srv-stripped" --client "$out/libvulkan_droidbridge.so" > "$work/b.txt" 2>&1; rc=$?
[ $rc != 0 ] && grep -q 'VKBRIDGE_LATLOG' "$work/b.txt"
step $? "a server without VKBRIDGE_LATLOG fails and names it (rc $rc): $(tail -1 "$work/b.txt")"
[ $fails = 0 ] && echo "OK: diag strings checked (2 steps)" || { echo "FAILED: $fails of 2 steps"; exit 1; }
