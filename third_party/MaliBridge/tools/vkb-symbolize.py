#!/usr/bin/env python3
"""Name libvkbridge_server.so / libvkbridge_jni.so offsets in a player log (crash.log, vkbridge-server.log) by build id.

scripts/build-server-android.sh links a GNU build id into both outputs and keeps an unstripped copy of each in the symbol store
(VKB_SYMBOL_STORE, default ~/.local/share/malibridge-symbols): <store>/<build id>/<file>, one line per copy in <store>/index.tsv
(build id, file, git describe, path, date). This tool reads a log on stdin (or files as arguments), finds
  'pc 0x<offset> libvkbridge_server.so (BuildId: <id>)'  (our crash-frame lines, debuggerd's '#NN pc' lines)
  'libvkbridge_server.so+0x<offset>'                      (our crash lines, 'called from' lists)
and prints each line with '[= function+0xNN]' after the frame. The build id comes from the line; when it is missing, 'none' or
redacted, --build-id <id> or --describe <git describe> (the server log's 'Build v...' line) picks the copy.
Usage: vkb-symbolize.py [--build-id ID] [--describe DESC] [log ...]   Reads logs as data only."""
import bisect, os, re, subprocess, sys

STORE = os.environ.get("VKB_SYMBOL_STORE") or os.path.expanduser("~/.local/share/malibridge-symbols")
LIBS = ("libvkbridge_server.so", "libvkbridge_jni.so")
PC = re.compile(r"pc (?:0x)?([0-9a-fA-F]+)\s+\S*?(libvkbridge_(?:server|jni)\.so)(?:\s*\(BuildId: ([^)]*)\))?")
PLUS = re.compile(r"(libvkbridge_(?:server|jni)\.so)\+0x([0-9a-fA-F]+)")

def index():
    rows = []
    try:
        for l in open(os.path.join(STORE, "index.tsv"), errors="replace"):
            p = l.rstrip("\n").split("\t")
            if len(p) >= 4: rows.append(p)
    except OSError:
        pass
    return rows

def find(lib, bid, desc, rows):
    if bid and re.fullmatch(r"[0-9a-fA-F]{16,64}", bid):
        for r in rows:
            if r[0].lower() == bid.lower() and r[1] == lib: return r[3], None
        return None, "build id %s (%s) is not in the symbol store %s" % (bid, lib, STORE)
    if desc:
        hits = [r for r in rows if r[2] == desc and r[1] == lib]
        if hits: return hits[-1][3], None
        return None, "describe %s (%s) is not in the symbol store %s" % (desc, lib, STORE)
    return None, "no build id on the line and no --build-id/--describe given"

_syms = {}
def symbols(path):
    if path not in _syms:
        nm = os.environ.get("VKB_NM") or "nm"
        out = subprocess.run([nm, "--defined-only", path], capture_output=True, text=True).stdout
        t = []
        for l in out.splitlines():
            p = l.split()
            if len(p) == 3 and p[1] in "tTwW": t.append((int(p[0], 16), p[2]))
        t.sort()
        _syms[path] = ([a for a, _ in t], [n for _, n in t])
    return _syms[path]

def name(path, off):
    addrs, names = symbols(path)
    i = bisect.bisect_right(addrs, off) - 1
    return "%s+0x%x" % (names[i], off - addrs[i]) if i >= 0 else "?"

def main(argv):
    bid_opt = desc = None; files = []
    i = 0
    while i < len(argv):
        if argv[i] == "--build-id": bid_opt = argv[i + 1]; i += 2
        elif argv[i] == "--describe": desc = argv[i + 1]; i += 2
        else: files.append(argv[i]); i += 1
    rows = index()
    src = [open(f, errors="replace") for f in files] or [sys.stdin]
    said = set()
    for fh in src:
        for line in fh:
            line = line.rstrip("\n"); notes = []
            hits = [(m.group(2), m.group(1), m.group(3)) for m in PC.finditer(line)] + [(m.group(1), m.group(2), None) for m in PLUS.finditer(line)]
            for lib, off, bid in hits:
                path, why = find(lib, bid if bid and bid.lower() != "none" else bid_opt, desc, rows)
                if path: notes.append("[%s+0x%x = %s]" % (lib, int(off, 16), name(path, int(off, 16))))
                elif why not in said:
                    said.add(why); notes.append("[%s]" % why)
            print(line + ("  " + " ".join(notes) if notes else ""))

if __name__ == "__main__":
    main(sys.argv[1:])
