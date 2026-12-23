#!/usr/bin/env python3
"""The translator id the client sends in its hello (client/conn.c translator_hash), from DLL files:
   recipe_xlid.py <d3d11.dll> <dxgi.dll>      (dxvk; vkd3d: <d3d12.dll> <d3d12core.dll>)
Files in the order given, each named by its basename, as the client reads them from system32."""
import os, sys
M = (1 << 64) - 1
def fnv(h, data):
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & M
    return h
h = 0xcbf29ce484222325
for p in sys.argv[1:]:
    h = fnv(h, os.path.basename(p).encode())
    d = open(p, 'rb').read()
    h = fnv(h, d)
    h = fnv(h, len(d).to_bytes(8, 'little'))
print("%016x" % (h | 1))
