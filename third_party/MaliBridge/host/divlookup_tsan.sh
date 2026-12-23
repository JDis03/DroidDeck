#!/bin/bash
# ThreadSanitizer run of divlookup_unit (the divisor emulation's lock-free record table against creates, destroys and growth).
# Build first: make -C host TSAN=1 $PWD/host/out-tsan/divlookup_unit. Not part of run_tests.sh (needs the TSan build). setarch -R: TSan wants no ASLR.
cd "$(dirname "$0")"
bin=$PWD/out-tsan/divlookup_unit
[ -x "$bin" ] || { echo "FAILED: build first: make -C host TSAN=1 \$PWD/out-tsan/divlookup_unit"; exit 1; }
log=$(mktemp)
TSAN_OPTIONS="halt_on_error=0 history_size=4" setarch -R "$bin" --no-bench >"$log" 2>&1
rc=$?
n=$(grep -c 'WARNING: ThreadSanitizer' "$log")
if [ "$n" != 0 ] || [ $rc != 0 ]; then grep -E 'WARNING|SUMMARY|^FAIL' "$log" | head; echo "FAILED: rc $rc, $n TSan report(s) (log $log)"; exit 1; fi
echo "OK: $(grep -c '^PASS' "$log") checks under ThreadSanitizer, no report ($(grep -o '[0-9]* binds against' "$log"))"
rm -f "$log"
