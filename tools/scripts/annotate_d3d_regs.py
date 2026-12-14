"""Adds Xenos register names to classify_d3d.py output (device register shadow blocks)."""
import re, sys
names = {}
for m in re.finditer(r'XE_GPU_REGISTER\((0x[0-9A-Fa-f]+),\s*\w+,\s*(\w+)\)', open(sys.argv[1]).read()):
    names[int(m.group(1), 16)] = m.group(2)
# (device offset, first register, register count) - from the draw-time flush (sub_8264BA18)
BLOCKS = [(0x2880, 0x2000, 19), (0x28CC, 0x2100, 21), (0x2920, 0x2180, 5), (0x2934, 0x2200, 12), (0x2964, 0x2280, 21)]
def reg(off):
    for b, r, n in BLOCKS:
        if b <= off < b + 4 * n:
            return r + (off - b) // 4
for line in open(sys.argv[2]):
    m = re.search(r'st\[([^\]]*)\]', line)
    regs = []
    for st in m.group(1).split():
        if '+' not in st:
            continue
        try:
            o = int(st.split('+')[1], 16)
        except ValueError:
            continue
        r = reg(o & ~3)
        if r is not None:
            regs.append(names.get(r, hex(r)))
    print(line.rstrip() + ('  REGS: ' + ' '.join(dict.fromkeys(regs)) if regs else ''))
