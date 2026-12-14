"""Emit XenonRecomp `functions = [...]` entries for jump-table functions not covered by .pdata.

XenonRecomp's fallback analysis ends such functions at the first bctr, cutting off the
switch targets.  For every switch table (from switch_tables.toml) whose bctr lies outside
any .pdata function, the function is taken as:
  start = first instruction after the preceding zero padding / .pdata function end
  end   = first zero padding word (or next .pdata start) after the last switch target
Zero words never occur inside MSVC-generated PPC code, so padding is a reliable separator.

usage: fix_switch_functions.py image.bin switch_tables.toml
"""
import bisect, re, struct, sys

BASE = 0x82000000
PDATA, PDATA_SIZE = 0x820F5800, 0x25988


def main():
    d = open(sys.argv[1], "rb").read()
    u32 = lambda a: struct.unpack(">I", d[a - BASE:a - BASE + 4])[0]

    pdata = []
    for o in range(PDATA - BASE, PDATA - BASE + PDATA_SIZE, 8):
        begin, data = struct.unpack(">II", d[o:o + 8])
        if begin:
            pdata.append((begin, begin + ((data >> 8) & 0x3FFFFF) * 4))
    pdata.sort()
    pstarts = [p[0] for p in pdata]
    pends = sorted(p[1] for p in pdata)

    def covered(a):
        i = bisect.bisect_right(pstarts, a) - 1
        return i >= 0 and pdata[i][0] <= a < pdata[i][1]

    # every `bl` target is a real function entry: use them as boundaries
    text_start, text_size = 0x82120000, 0x7CD314
    bl_targets = set()
    for a in range(text_start, text_start + text_size, 4):
        i = u32(a)
        if (i >> 26) == 18 and (i & 3) == 1:  # bl (LK=1, AA=0)
            off = i & 0x03FFFFFC
            if off & 0x02000000:
                off -= 0x04000000
            bl_targets.add((a + off) & 0xFFFFFFFF)
    bl_sorted = sorted(bl_targets)

    toml = open(sys.argv[2]).read()
    funcs = {}
    for block in toml.split("[[switch]]")[1:]:
        base = int(re.search(r"base = 0x([0-9A-F]+)", block).group(1), 16)
        labels = [int(x, 16) for x in re.findall(r"^\s+0x([0-9A-F]+),", block, re.M)]
        if covered(base):
            continue

        lo_bound = pends[bisect.bisect_right(pends, base) - 1]
        start = base
        while start > lo_bound and u32(start - 4) != 0:
            start -= 4

        # the guard (cmplwi/bgt) sits a few instructions before `base`; a bl target in
        # (start, base] is the real entry of this function
        k = bisect.bisect_right(bl_sorted, base) - 1
        if k >= 0 and start < bl_sorted[k] <= base:
            start = bl_sorted[k]

        hi_bound = pstarts[bisect.bisect_right(pstarts, base)]
        last = max(labels + [base])
        k = bisect.bisect_right(bl_sorted, last)
        if k < len(bl_sorted):
            hi_bound = min(hi_bound, bl_sorted[k])
        end = last + 4
        while end < hi_bound and u32(end) != 0:
            end += 4

        prev = funcs.get(start)
        funcs[start] = max(prev or 0, end)

    print("functions = [")
    for start, end in sorted(funcs.items()):
        print(f"    {{ address = 0x{start:X}, size = 0x{end - start:X} }},")
    print("]")
    print(f"# {len(funcs)} functions", file=sys.stderr)


if __name__ == "__main__":
    main()
