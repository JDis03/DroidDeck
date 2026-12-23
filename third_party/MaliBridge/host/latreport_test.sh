#!/bin/bash
# tools/latency_report.py: p95 and p99 per stage next to the median and p90 (table columns + --json keys p95_ms/p99_ms).
# Fixture: 100 bridge frames whose queued->server stage is 1..100 ms -> median 50.5, p90 90.1, p95 95.05, p99 99.01 (linear
# interpolation, the tool's pct()). Prints "OK: ..." / "FAILED: ..." last. (Idea from community PR #92, rebuilt on our own code.)
cd "$(dirname "$0")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
{ echo "# vkbridge latency log 1: F pid comm n queued server gpu_done committed shown flags; CLOCK_MONOTONIC ns, 0 not seen"
  for i in $(seq 1 100); do q=$((1000000000 + i * 1000000000)); echo "F 42 game.exe $i $q $((q + i * 1000000)) $((q + i * 1000000 + 5000000)) $((q + i * 1000000 + 6000000)) $((q + i * 1000000 + 8000000)) 0"; done; } > "$work/vkbridge-latency.log"
python3 -I ../tools/latency_report.py --json "$work/out.json" "$work/vkbridge-latency.log" > "$work/table.txt" 2>&1; rc=$?
python3 -I - "$work/out.json" "$work/table.txt" $rc <<'PY'
import json, sys
js, tab, rc = sys.argv[1], sys.argv[2], int(sys.argv[3])
fails = []
text = open(tab).read()
if rc != 0: fails.append('tool rc %d' % rc)
if 'p95 ms' not in text or 'p99 ms' not in text: fails.append('table has no p95/p99 columns')
try:
    d = json.load(open(js))
except Exception as e:
    d = None; fails.append('json: %s' % e)
def rows(o):
    if isinstance(o, dict):
        if 'stage' in o and 'median_ms' in o: yield o
        for v in o.values(): yield from rows(v)
    elif isinstance(o, list):
        for v in o: yield from rows(v)
r = [x for x in rows(d) if x.get('n') == 100 and abs(x.get('median_ms', 0) - 50.5) < 0.01] if d else []
if not r: fails.append('no 100-sample stage with median 50.5 in the json')
else:
    x = r[0]
    if abs((x.get('p95_ms') or 0) - 95.05) > 0.01 or abs((x.get('p99_ms') or 0) - 99.01) > 0.01:
        fails.append('p95/p99 %s/%s (want 95.05/99.01)' % (x.get('p95_ms'), x.get('p99_ms')))
print('FAILED: ' + '; '.join(fails) if fails else 'OK: p95/p99 per stage in the table and the json (95.05 / 99.01 on the fixture)')
sys.exit(1 if fails else 0)
PY
