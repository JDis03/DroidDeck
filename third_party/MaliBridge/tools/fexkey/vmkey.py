#!/usr/bin/env python3
"""FEX ExtendedVolatileMetadata key for one hot loop of a PE executable (Witcher 3 fps, 11-22).

Our FEX (FEXCore Core.cpp, block loop): a decoded block gets TSO off (ForceDisabled) for its instructions only when the whole
block lies in a volatile-metadata valid range AND at least one LISTED instruction lies inside it; the listed instruction itself
keeps TSO (ForceEnabled). A bare module name (FEX_EXTENDEDVOLATILEMETADATA=witcher3.exe) only makes the module a valid range:
blocks without a listed instruction keep the global TSO setting, so it changes nothing for a loop with no PE-listed access
(The Witcher 3's vertex interleave loop witcher3.exe+0x1e447c0..0x1e4487e: 0 of 30,589 listed, per another stack's patch).

This tool disassembles the range of the given exe (objdump, Intel syntax), checks it is the loop it should be (--shape w3: per
iteration 10 32-bit stores, a 0x28-byte element stride, a backward branch inside the range), and writes a key that lists EVERY
instruction of the range that touches no memory (a listed instruction keeps TSO, which costs nothing when it has no memory
access), so every FEX block of the loop that holds one non-memory instruction runs its loads/stores without TSO. Then it
simulates FEX's rule on its own split of the range into blocks (split at branches and branch targets) and prints how many
memory instructions run without TSO under: no key, a bare module name, the generated key.

  vmkey.py <exe> [--range 1e447c0-1e4487e] [--module witcher3.exe] [--shape w3|none]
Prints 'KEY <value>' (for FEX_EXTENDEDVOLATILEMETADATA) and 'SIM ...' lines; exit 0, or 2 when the shape check fails (the
exe is another build: the offsets do not hold, do not use the key), 1 on errors.
"""
import argparse, hashlib, re, struct, subprocess, sys


def pe_info(path):
    d = open(path, 'rb').read()
    if d[:2] != b'MZ':
        raise SystemExit('not a PE (no MZ)')
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    if d[pe:pe + 4] != b'PE\0\0':
        raise SystemExit('not a PE (no PE signature)')
    nsec, = struct.unpack_from('<H', d, pe + 6)
    optsz, = struct.unpack_from('<H', d, pe + 20)
    opt = pe + 24
    magic, = struct.unpack_from('<H', d, opt)
    base = struct.unpack_from('<Q', d, opt + 24)[0] if magic == 0x20b else struct.unpack_from('<I', d, opt + 28)[0]
    secs = []
    for i in range(nsec):
        s = pe + 24 + optsz + 40 * i
        name = d[s:s + 8].rstrip(b'\0').decode('latin1')
        vsz, va, rsz, raw = struct.unpack_from('<IIII', d, s + 8)
        ch, = struct.unpack_from('<I', d, s + 36)
        secs.append((name, va, max(vsz, rsz), raw, rsz, ch))
    return d, base, secs


def disasm(path, base, lo, hi):
    out = subprocess.run(['objdump', '-d', '-M', 'intel', '--no-show-raw-insn', '--start-address=0x%x' % (base + lo),
                          '--stop-address=0x%x' % (base + hi), path], capture_output=True, text=True, check=True).stdout
    ins = []
    for line in out.splitlines():
        m = re.match(r'\s*([0-9a-f]+):\s+(\S+)\s*(.*)$', line)
        if not m:
            continue
        ins.append((int(m.group(1), 16) - base, m.group(2), m.group(3).strip()))
    return ins


def is_mem(mn, ops):
    if mn in ('lea', 'nop') or mn.startswith('nop'):
        return False  # lea computes an address, touches nothing
    return '[' in ops or mn.startswith(('push', 'pop', 'call', 'ret', 'movs', 'stos', 'lods', 'cmps', 'scas'))


def is_store(mn, ops):
    if not is_mem(mn, ops):
        return False
    first = ops.split(',')[0]
    return '[' in first and not mn.startswith(('cmp', 'test'))


def branch_target(mn, ops):
    if mn.startswith('j') or mn.startswith('loop'):
        m = re.match(r'([0-9a-f]+)', ops)
        return int(m.group(1), 16) if m else None
    return None


def blocks(ins, base, lo, hi):
    """split at every branch (after it) and every in-range branch target"""
    starts = {ins[0][0]} if ins else set()
    for i, (a, mn, ops) in enumerate(ins):
        t = branch_target(mn, ops)
        if t is not None or mn.startswith('ret'):
            if i + 1 < len(ins):
                starts.add(ins[i + 1][0])
            if t is not None and lo <= t - base < hi:
                starts.add(t - base)
    out, cur = [], []
    for x in ins:
        if x[0] in starts and cur:
            out.append(cur)
            cur = []
        cur.append(x)
    if cur:
        out.append(cur)
    return out


def simulate(blks, ranges, listed):
    """FEX Core.cpp: a block fully inside a valid range with a listed instruction inside it: every other instruction ForceDisabled"""
    off = 0
    for b in blks:
        s, e = b[0][0], b[-1][0] + 1
        if not any(r0 <= s and e <= r1 for r0, r1 in ranges):
            continue
        if not any(s <= x <= b[-1][0] for x in listed):
            continue
        off += sum(1 for (a, mn, ops) in b if is_mem(mn, ops) and a not in listed)
    return off


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('exe')
    ap.add_argument('--range', default='1e447c0-1e4487e')
    ap.add_argument('--module', default='witcher3.exe')
    ap.add_argument('--shape', default='w3')
    a = ap.parse_args()
    lo, hi = (int(x, 16) for x in a.range.split('-'))
    d, base, secs = pe_info(a.exe)
    sec = [s for s in secs if s[1] <= lo and hi <= s[1] + s[2]]
    if not sec or not (sec[0][5] & 0x20000000):
        print('FAIL range %x-%x is not inside an executable section' % (lo, hi))
        return 2
    name, va, size, raw, rsz, _ = sec[0]
    code = d[raw + lo - va: raw + hi - va]
    print('EXE %s sha256 %s image base 0x%x section %s; range bytes sha256 %s' % (a.exe, hashlib.sha256(d).hexdigest()[:16], base, name,
                                                                               hashlib.sha256(code).hexdigest()[:16]))
    ins = disasm(a.exe, base, lo, hi)
    # the range must start on an instruction boundary: decoding from 256 bytes before (x86 decoding resynchronises within a
    # few instructions) must pass through lo
    pre = disasm(a.exe, base, max(va, lo - 256), lo + 16)
    if not ins or ins[0][0] != lo or lo not in {x[0] for x in pre}:
        print('FAIL the range does not start on an instruction (first decoded at %s)' % (hex(ins[0][0]) if ins else 'none'))
        return 2
    mem = [x for x in ins if is_mem(x[1], x[2])]
    stores = [x for x in ins if is_store(x[1], x[2])]
    st32 = [x for x in stores if 'DWORD PTR' in x[2] and x[1] == 'mov']
    back = [x for x in ins if (branch_target(x[1], x[2]) or 1 << 62) - base < x[0] and lo <= branch_target(x[1], x[2]) - base < hi]
    stride = [x for x in ins if re.search(r',\s*0x28$', x[2]) and x[1] in ('add', 'sub', 'lea')] + \
             [x for x in ins if x[1] == 'lea' and '+0x28]' in x[2]]
    blks = blocks(ins, base, lo, hi)
    print('RANGE %d instructions, %d touch memory (%d stores, %d of them 32-bit movs), %d blocks, %d backward branches, %d 0x28 steps'
          % (len(ins), len(mem), len(stores), len(st32), len(blks), len(back), len(stride)))
    if a.shape == 'w3':
        ok = len(st32) >= 10 and back and stride
        print('SHAPE w3 (10 32-bit stores an element, 0x28 stride, a loop): %s' % ('ok' if ok else 'NOT this build\'s loop'))
        if not ok:
            for x in ins:
                print('  %x %s %s' % x)
            return 2
    listed = sorted(x[0] for x in ins if not is_mem(x[1], x[2]))
    uncovered = [b for b in blks if not any(not is_mem(mn, ops) for (_, mn, ops) in b)]
    key = '%s;%x-%x;%s' % (a.module, lo, hi, ','.join('%x' % x for x in listed))
    print('KEY %s' % key)
    print('SIM memory instructions without TSO: no key 0, bare module name %d, this key %d of %d (blocks without a non-memory '
          'instruction, still TSO: %d)' % (simulate(blks, [(lo, hi)], []), simulate(blks, [(lo, hi)], listed), len(mem), len(uncovered)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
