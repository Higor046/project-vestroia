"""Disassemble whole functions (bounds from ppc_func_mapping + next start).
usage: disfunc.py image.bin ppc_func_mapping.cpp addr[,addr...] [max_insns]"""
import bisect, re, sys
import capstone

BASE = 0x82000000
d = open(sys.argv[1], 'rb').read()
starts = sorted(set(int(x, 16) for x in re.findall(r'\{\s*0x([0-9A-Fa-f]{8})', open(sys.argv[2]).read())))
limit = int(sys.argv[4]) if len(sys.argv) > 4 else 400
md = capstone.Cs(capstone.CS_ARCH_PPC, capstone.CS_MODE_32 | capstone.CS_MODE_BIG_ENDIAN)
md.skipdata = True
for a in sys.argv[3].split(','):
    a = int(a, 16)
    k = bisect.bisect_right(starts, a)
    end = starts[k] if k < len(starts) else a + 0x400
    end = min(end, a + 4 * limit)
    print(f'==== {a:08X} ({(end - a) // 4} insns)')
    for i in md.disasm(d[a - BASE:end - BASE], a):
        print(f'{i.address:08X}  {i.mnemonic:8s} {i.op_str}')
