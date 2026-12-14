"""Find setjmp/longjmp candidates: consecutive std/ld of r14,r15 relative to r3."""
import struct, sys

BASE = 0x82000000
d = open(sys.argv[1], "rb").read()
start, size = 0x82120000, 0x7CD314
n = size // 4
w = struct.unpack(f">{n}I", d[start - BASE:start - BASE + n * 4])
for k in range(n):
    if w[k] >> 26 == 58 and (w[k] >> 21) & 31 == 14 and (w[k] & 0xFFFC) == 0xA0:
        print(f"ld r14,0xa0(r{(w[k] >> 16) & 31})", hex(start + 4 * k))
for k in range(n - 1):
    a, b = w[k], w[k + 1]
    for nm, op in (("std", 62), ("ld", 58), ("stw", 36), ("lwz", 32)):
        if (a >> 26 == op and (a >> 21) & 31 == 14 and (a >> 16) & 31 == 3
                and b >> 26 == op and (b >> 21) & 31 == 15 and (b >> 16) & 31 == 3):
            print(nm, hex(start + 4 * k))
