"""Find code that builds PM4 type-3 packet headers (lis + ori/addi) and group by function.
usage: find_pm4_writers.py image.bin ppc_func_mapping.cpp"""
import re, struct, sys
from collections import defaultdict

BASE = 0x82000000
OPS = {0x22: 'DRAW_INDX', 0x36: 'DRAW_INDX_2', 0x2D: 'SET_CONSTANT', 0x2E: 'SET_CONSTANT2',
       0x27: 'IM_LOAD', 0x2B: 'IM_LOAD_IMMEDIATE', 0x2F: 'LOAD_ALU_CONSTANT', 0x46: 'EVENT_WRITE',
       0x58: 'EVENT_WRITE_SHD', 0x5B: 'EVENT_WRITE_EXT', 0x3C: 'WAIT_REG_MEM', 0x3D: 'MEM_WRITE',
       0x10: 'NOP', 0x3E: 'REG_RMW', 0x48: 'ME_INIT', 0x4C: 'COND_WRITE', 0x21: 'INVALIDATE_STATE',
       0x45: 'SET_SHADER_CONSTANTS', 0x2C: 'SET_BIN_MASK?', 0x50: 'SET_BIN_MASK_LO', 0x23: 'VIZ_QUERY',
       0x3F: 'COND_EXEC', 0x30: 'CONTEXT_UPDATE', 0x12: 'INTERRUPT', 0x26: 'INDIRECT_BUFFER_PFD',
       0x3F: 'INDIRECT_BUFFER', 0x25: 'XE_SWAP?', 0x14: 'REG_TO_MEM?'}

def funcs(path):
    starts = []
    for m in re.finditer(r'\{\s*0x([0-9A-Fa-f]{8})', open(path).read()):
        starts.append(int(m.group(1), 16))
    return sorted(set(starts))

def main():
    d = open(sys.argv[1], 'rb').read()
    starts = funcs(sys.argv[2])
    import bisect
    words = struct.unpack('>%dI' % (len(d) // 4), d[:len(d) // 4 * 4])
    hits = defaultdict(list)
    for i, w in enumerate(words):
        op = w >> 26
        if op == 15 and ((w >> 16) & 31) == 0:  # lis rD, imm
            rd = (w >> 21) & 31
            hi = (w & 0xFFFF) << 16
            if (hi >> 30) != 3:
                continue
            for j in range(i + 1, min(i + 10, len(words))):
                w2 = words[j]
                op2 = w2 >> 26
                if op2 == 24 and ((w2 >> 21) & 31) == rd:  # ori rA, rS, imm  (rS at 21, rA at 16)
                    v = hi | (w2 & 0xFFFF)
                elif op2 == 14 and ((w2 >> 16) & 31) == rd:  # addi rD, rA, simm
                    s = w2 & 0xFFFF
                    s = s - 0x10000 if s & 0x8000 else s
                    v = (hi + s) & 0xFFFFFFFF
                else:
                    continue
                if (v >> 30) == 3 and (v & 0xFF) == 0:
                    pop = (v >> 8) & 0x7F
                    addr = BASE + 4 * i
                    k = bisect.bisect_right(starts, addr) - 1
                    f = starts[k] if k >= 0 else 0
                    hits[f].append((addr, pop, ((v >> 16) & 0x3FFF) + 1))
                break
    for f in sorted(hits):
        desc = ', '.join(f"{OPS.get(p, hex(p))}x{c}" for _, p, c in hits[f])
        print(f"{f:08X}: {desc}")

main()
