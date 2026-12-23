#!/usr/bin/env python3
"""clampshape: the heap-clamped twin of a SPIR-V compute module (what dxil-spirv's MB_HEAP_CLAMP_ALL,
MaliBridge's heap-clamped vkd3d-proton, makes of it; dxil_resources.cpp ~791-838).

A single (non-array) image, sampler or buffer-block resource variable is first made a runtime array of
that type (the heap) and every use of it goes through an OpAccessChain at index 0. Then every OpAccessChain into a descriptor array (a variable whose type is a runtime array, or a sized
array indexed by something that is not a constant, of images, samplers or buffer blocks) gets its
first index replaced by  UMin(index, OpArrayLength(<introspection buffer>, 0) - 1)  where the
introspection buffer is a new StorageBuffer block variable { uint[] } (set 15, binding 0).
Nothing else changes. Usage: clampshape.py in.spv out.spv  (prints "<n> wrapped" or "no array",
exit 0; a module without such an access chain is copied as it is). Python 3 standard library only."""
import struct, sys

NORES = {0, 2, 3, 4, 5, 6, 8, 10, 14, 15, 16, 17, 56, 62, 63, 64, 71, 72, 74, 75, 224, 225, 246, 247, 249, 250, 251,
         252, 253, 254, 255, 317}
RESONLY = set(range(19, 40)) | {7, 11, 248, 321, 322}   # types, string, ext import, label
OP_TYPE_INT, OP_TYPE_STRUCT, OP_TYPE_RARR, OP_TYPE_ARR, OP_TYPE_PTR = 21, 30, 29, 28, 32
OP_CONST, OP_VAR, OP_ACCESS, OP_EXTINST, OP_FUNCTION = 43, 59, 65, 12, 54


def parse(w):
    i, out = 5, []
    while i < len(w):
        n = w[i] >> 16
        if n == 0:
            raise SystemExit("bad word count")
        out.append(list(w[i:i + n]))
        i += n
    return out


def main(src, dst):
    raw = open(src, "rb").read()
    w = struct.unpack("<%dI" % (len(raw) // 4), raw)
    ins = parse(w)
    op = lambda x: x[0] & 0xffff
    ty, defs = {}, {}
    for x in ins:
        o = op(x)
        if o in RESONLY and len(x) > 1:
            defs[x[1]] = x
        elif o not in NORES and len(x) > 2:
            defs[x[2]] = x
            ty[x[2]] = x[1]
    if not any(op(x) == 15 and x[1] == 5 for x in ins):      # no GLCompute entry point
        open(dst, "wb").write(raw)
        print("not compute")
        return
    # descriptor-array variables
    arrvar = {}
    for x in ins:
        if op(x) == OP_VAR:
            p = defs.get(x[1])
            if p and op(p) == OP_TYPE_PTR:
                a = defs.get(p[3])
                if a and op(a) in (OP_TYPE_RARR, OP_TYPE_ARR):
                    arrvar[x[2]] = op(a) == OP_TYPE_RARR
    # single resource variables to promote: Image/Sampler/SampledImage in UniformConstant, Block structs in Uniform (a storage buffer's runtime array
    # member cannot sit in an array of buffers, those stay)
    # (DescriptorSet decorated), every use of them an OpLoad / OpStore / OpAccessChain / OpInBoundsAccessChain / OpImageTexelPointer
    decorated = {x[1] for x in ins if op(x) == 71 and len(x) > 2 and x[2] == 34}
    blocks = {x[1] for x in ins if op(x) == 71 and len(x) > 2 and x[2] == 2}
    promo = {}
    for x in ins:
        if op(x) == OP_VAR and x[2] in decorated and x[2] not in arrvar:
            p = defs.get(x[1]); a = defs.get(p[3]) if p and op(p) == OP_TYPE_PTR else None
            if a and ((x[3] == 0 and op(a) in (25, 26, 27)) or (x[3] == 2 and op(a) == OP_TYPE_STRUCT and p[3] in blocks)):
                promo[x[2]] = (x[1], x[3], p[3])      # pointer type, storage class, pointee
    USE = {61: 3, 62: 1, 65: 3, 66: 3, 60: 3}          # opcode: word holding the pointer
    infn = False
    for x in ins:
        o = op(x)
        if o == OP_FUNCTION:
            infn = True
        if infn and o not in (56,):
            for v in list(promo):
                if v in x[1:] and not (o in USE and x[USE[o]] == v and x[1:].count(v) == 1):
                    del promo[v]
    targets = []
    for k, x in enumerate(ins):
        if op(x) == OP_ACCESS and len(x) > 4 and x[3] in arrvar:
            idx = x[4]
            if arrvar[x[3]] or op(defs.get(idx, [0])) != OP_CONST:
                targets.append(k)
        elif infn and op(x) in USE and x[USE[op(x)]] in promo:
            targets.append(k)
    if not targets:
        open(dst, "wb").write(raw)
        print("no array")
        return
    bound = w[3]
    new = lambda: [bound]
    nid = [bound]

    def fresh():
        nid[0] += 1
        return nid[0] - 1

    # reuse uint and const 1
    uint = next((x[1] for x in ins if op(x) == OP_TYPE_INT and x[2] == 32 and x[3] == 0), None)
    glsl = next((x[1] for x in ins if op(x) == 11 and bytes(struct.pack("<%dI" % (len(x) - 2), *x[2:])).startswith(b"GLSL.std.450")), None)
    types_add, annot_add, head_add, imp_add = [], [], [], []
    if uint is None:
        uint = fresh(); types_add.append([OP_TYPE_INT | (4 << 16), uint, 32, 0])
    one = next((x[2] for x in ins if op(x) == OP_CONST and x[1] == uint and x[3] == 1 and len(x) == 4), None)
    if one is None:
        one = fresh(); types_add.append([OP_CONST | (4 << 16), uint, one, 1])
    zero = None
    if promo:
        zero = next((x[2] for x in ins if op(x) == OP_CONST and x[1] == uint and x[3] == 0 and len(x) == 4), None)
        if zero is None:
            zero = fresh(); types_add.append([OP_CONST | (4 << 16), uint, zero, 0])
        for nm in (b"SPV_EXT_descriptor_indexing\0", ):
            if w[1] < 0x10500 and not any(op(x) == 10 and nm[:-1] in struct.pack("<%dI" % (len(x) - 1), *x[1:]) for x in ins):
                nm = nm + b"\0" * (-len(nm) % 4)
                head_add.insert(0, [10 | ((1 + len(nm) // 4) << 16)] + list(struct.unpack("<%dI" % (len(nm) // 4), nm)))
        cap_add = [[17 | (2 << 16), 5302]] if not any(op(x) == 17 and x[1] == 5302 for x in ins) else []
    if glsl is None:
        glsl = fresh()
        name = b"GLSL.std.450\0\0\0\0"
        imp_add.append([11 | ((2 + len(name) // 4) << 16), glsl] + list(struct.unpack("<%dI" % (len(name) // 4), name)))
    if w[1] < 0x10300 and not any(op(x) == 10 and b"SPV_KHR_storage_buffer_storage_class" in struct.pack("<%dI" % (len(x) - 1), *x[1:]) for x in ins):
        name = b"SPV_KHR_storage_buffer_storage_class\0\0\0\0"[:((len("SPV_KHR_storage_buffer_storage_class") + 4) // 4) * 4]
        head_add.insert(0, [10 | ((1 + len(name) // 4) << 16)] + list(struct.unpack("<%dI" % (len(name) // 4), name)))
    rarr, st, pst, var = fresh(), fresh(), fresh(), fresh()
    annot_add += [[71 | (4 << 16), rarr, 6, 4],                     # ArrayStride 4
                  [71 | (3 << 16), st, 2],                          # Block
                  [72 | (5 << 16), st, 0, 35, 0],                   # Offset 0
                  [71 | (4 << 16), var, 34, 15],                    # DescriptorSet 15
                  [71 | (4 << 16), var, 33, 0]]                     # Binding 0
    types_add += [[OP_TYPE_RARR | (3 << 16), rarr, uint], [OP_TYPE_STRUCT | (3 << 16), st, rarr],
                  [OP_TYPE_PTR | (4 << 16), pst, 12, st], [OP_VAR | (4 << 16), pst, var, 12]]
    # instruction stream
    out, tset = [], set(targets)
    for k, x in enumerate(ins):
        if op(x) == OP_VAR and x[2] in promo:
            pt, sc, pointee = promo[x[2]]
            r2, pa = fresh(), fresh()
            out.append([OP_TYPE_RARR | (3 << 16), r2, pointee])
            out.append([OP_TYPE_PTR | (4 << 16), pa, sc, r2])
            x = list(x); x[1] = pa
        elif k in tset and op(x) in USE and x[USE[op(x)]] in promo:
            v = x[USE[op(x)]]
            ln, lm1, m, c = fresh(), fresh(), fresh(), fresh()
            out.append([68 | (5 << 16), uint, ln, var, 0])
            out.append([130 | (5 << 16), uint, lm1, ln, one])
            out.append([OP_EXTINST | (7 << 16), uint, m, glsl, 38, zero, lm1])
            out.append([OP_ACCESS | (5 << 16), promo[v][0], c, v, m])
            x = list(x); x[USE[op(x)]] = c
            out.append(x)
            continue
        elif k in tset:
            idx = x[4]
            it = ty.get(idx, uint)
            ln, lm1, m = fresh(), fresh(), fresh()
            pre = []
            pre.append([68 | (5 << 16), uint, ln, var, 0])                                        # OpArrayLength
            pre.append([130 | (5 << 16), uint, lm1, ln, one])                                     # OpISub
            c = lm1
            if it != uint:
                c = fresh(); pre.append([124 | (4 << 16), it, c, lm1])                            # OpBitcast
            pre.append([OP_EXTINST | (7 << 16), it, m, glsl, 38, idx, c])                         # UMin
            out += pre
            x = list(x); x[4] = m
        out.append(x)
    # splice the new module-level instructions
    final, did_head, did_annot, did_types, did_cap = [], False, False, False, False
    for x in out:
        o = op(x)
        if o == 15 and w[1] >= 0x10400:                    # SPIR-V 1.4+: every global a function uses is in the interface
            x = list(x) + [var] + [v for v in promo if v not in x]
        if not did_head and o in (11, 14):                 # extensions before the first import / the memory model
            final += head_add; did_head = True
        if o == 14:
            final += imp_add
        if promo and o == 17 and not did_cap:
            final += cap_add; did_cap = True
        if not did_annot and (o in (19, 20, 21, 22) or (o >= 19 and o <= 39) or o == 43):   # first type: annotations end
            final += annot_add; did_annot = True
        if not did_types and o == OP_FUNCTION:
            final += types_add; did_types = True
        final.append(x)
    flat = []
    for x in final:
        x = list(x)
        x[0] = (len(x) << 16) | (x[0] & 0xffff)
        flat += x
    hdr = list(w[:5]); hdr[3] = nid[0]
    # an SPIR-V 1.0-1.2 module needs the extension for StorageBuffer storage class
    open(dst, "wb").write(struct.pack("<%dI" % (len(hdr) + len(flat)), *(hdr + flat)))
    print("%d wrapped" % len(targets))


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
