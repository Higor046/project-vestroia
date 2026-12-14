"""Summarize externally-called D3D functions: size, device-relative stores, callees.
usage: classify_d3d.py image.bin ppc_func_mapping.cpp d3d_trace.txt [min_external]"""
import bisect, re, sys
import capstone

BASE = 0x82000000
d = open(sys.argv[1], 'rb').read()
starts = sorted(set(int(x, 16) for x in re.findall(r'\{\s*0x([0-9A-Fa-f]{8})', open(sys.argv[2]).read())))
minext = int(sys.argv[4]) if len(sys.argv) > 4 else 1
md = capstone.Cs(capstone.CS_ARCH_PPC, capstone.CS_MODE_32 | capstone.CS_MODE_BIG_ENDIAN)
md.detail = False
rows = []
for line in open(sys.argv[3]):
    if line.startswith('#'):
        continue
    p = line.split('|')[0].split()
    a, total, ext = int(p[0], 16), int(p[1]), int(p[2])
    if ext < minext:
        continue
    sample = line.split('|')[1].strip() if '|' in line else ''
    k = bisect.bisect_right(starts, a)
    end = starts[k] if k < len(starts) else a + 0x400
    n = (end - a) // 4
    dev = {'r3'}
    stores, calls = [], []
    for i in md.disasm(d[a - BASE:min(end, a + 0x1000) - BASE], a):
        ops = i.op_str.replace(' ', '').split(',')
        if i.mnemonic == 'mr' and ops[1] in dev:
            dev.add(ops[0])
        m = re.match(r'(st[bhwd]u?)', i.mnemonic)
        if m and len(ops) == 2:
            mm = re.match(r'(-?0x[0-9a-f]+|-?\d+)\((r\d+)\)', ops[1])
            if mm and mm.group(2) in dev:
                stores.append(f'{m.group(1)}+{int(mm.group(1), 0):X}')
        if i.mnemonic == 'bl' or (i.mnemonic == 'b' and int(ops[0], 16) not in range(a, end)):
            calls.append(ops[0][2:].upper())
    rows.append((ext, a, n, total, stores, calls, sample))
for ext, a, n, total, stores, calls, sample in sorted(rows, key=lambda r: r[1]):
    st = ' '.join(dict.fromkeys(stores))[:150]
    cl = ' '.join(dict.fromkeys(calls))[:90]
    print(f'{a:08X} n={n:<5} ext={ext:<7} st[{st}] call[{cl}] s[{sample[:70]}]')
