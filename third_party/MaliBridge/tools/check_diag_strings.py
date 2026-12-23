#!/usr/bin/env python3
"""Check that shipped MaliBridge binaries carry the switches every player log depends on.

    tools/check_diag_strings.py --server <vkbridge-server or libvkbridge_server.so> [--client <libvulkan_droidbridge.so>] ...

The server must hold VKBRIDGE_LATLOG, VKBRIDGE_STATS and the latency log header; the client VKBRIDGE_LATLOG and VKBRIDGE_STATS.
A build that lost one (a bad merge, a stripped or stale binary) would ship silently without the latency log or the stats lines.
Exit 0 when every file passes, 1 with the missing strings named. (Idea from community PR #91, rebuilt on our own code.)
"""
import argparse
import sys

NEED = {
    'server': [b'VKBRIDGE_LATLOG', b'VKBRIDGE_STATS', b'# vkbridge latency log 1'],
    'client': [b'VKBRIDGE_LATLOG', b'VKBRIDGE_STATS'],
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--server', action='append', default=[])
    ap.add_argument('--client', action='append', default=[])
    a = ap.parse_args()
    files = [('server', f) for f in a.server] + [('client', f) for f in a.client]
    if not files:
        sys.exit('check_diag_strings: no file given')
    bad = 0
    for kind, path in files:
        try:
            data = open(path, 'rb').read()
        except OSError as e:
            print('FAIL %s %s: %s' % (kind, path, e))
            bad += 1
            continue
        missing = [s.decode() for s in NEED[kind] if s not in data]
        if missing:
            bad += 1
            print('FAIL %s %s: missing %s' % (kind, path, ', '.join(missing)))
        else:
            print('ok   %s %s: %d of %d strings' % (kind, path, len(NEED[kind]), len(NEED[kind])))
    print('FAILED: %d of %d file(s)' % (bad, len(files)) if bad else 'OK: %d file(s) carry every diagnostic switch' % len(files))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
