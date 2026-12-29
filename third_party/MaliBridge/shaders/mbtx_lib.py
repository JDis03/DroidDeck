#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""shaders/build.sh: bc_decode.comp built with MB_TX_LIB (a fragment stand-in) -> a SPIR-V library exporting mb_tx for C2a
(NMS's encoders linked with our transcoder on the device). On spirv-dis text: the entry
point, its execution modes, the stand-in main and its in/out variables go; Linkage + an Export of mb_tx come in; names go.
usage: mbtx_lib.py <in.dis> <out.dis>"""
import re, sys
t = open(sys.argv[1]).read().split('\n')
fn = [l for l in t if re.match(r'\s*%mb_tx\S* = OpFunction ', l)]
if len(fn) != 1: sys.exit('mbtx_lib: expected one mb_tx function, found %d' % len(fn))
mb = fn[0].split('=')[0].strip()
out, skip = [], False
for l in t:
    s = l.strip()
    if re.match(r'%main = OpFunction ', s): skip = True
    if skip:
        if s == 'OpFunctionEnd': skip = False
        continue
    if re.match(r'(OpEntryPoint|OpExecutionMode|OpName|OpMemberName|OpSource|OpSourceExtension|OpString)\b', s): continue
    if re.match(r'OpDecorate %mb_(in|out) ', s): continue
    if re.match(r'%mb_(in|out) = OpVariable ', s): continue
    out.append(l)
txt = '\n'.join(out)
if re.search(r'%mb_(in|out)\b', txt): sys.exit('mbtx_lib: the stand-in in/out still used')
txt = re.sub(r'(\n\s*OpCapability Shader\n)', r'\1OpCapability Linkage\n', txt, count=1)
k = re.search(r'\n\s*OpDecorate ', txt)
k = k.start() if k else re.search(r'\n\s*%\S+ = OpType', txt).start()
txt = txt[:k] + '\nOpDecorate %s LinkageAttributes "mb_tx" Export' % mb + txt[k:]
open(sys.argv[2], 'w').write(txt)
