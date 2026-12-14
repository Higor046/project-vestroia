"""Find jump tables in a dumped Xbox 360 image and emit a XenonRecomp switch table TOML.

Unlike XenonAnalyse (exact instruction sequences), this walks back from every bctr to the
guarding `cmplwi crN, rX, N` + `bgt crN, default`, then emulates the straight-line code
between the branch and the bctr for each index 0..N to compute the targets.  This tolerates
scheduler-interleaved instructions and nops.

usage: switch_tables.py image.bin out.toml [text_start text_size]...
"""
import struct, sys

BASE = 0x82000000
MASK32 = 0xFFFFFFFF


def sext16(v):
    return v - 0x10000 if v & 0x8000 else v


def rotl32(v, n):
    n &= 31
    return ((v << n) | (v >> (32 - n))) & MASK32 if n else v


def mask32(mb, me):
    if mb <= me:
        m = 0
        for b in range(mb, me + 1):
            m |= 1 << (31 - b)
        return m
    return ~mask32(me + 1, mb - 1) & MASK32


class Unsupported(Exception):
    pass


class Image:
    def __init__(self, path):
        self.d = open(path, "rb").read()

    def u32(self, a):
        return struct.unpack(">I", self.d[a - BASE:a - BASE + 4])[0]

    def u16(self, a):
        return struct.unpack(">H", self.d[a - BASE:a - BASE + 2])[0]

    def u8(self, a):
        return self.d[a - BASE]

    def valid(self, a):
        return BASE <= a < BASE + len(self.d)


def fields(i):
    return i >> 26, (i >> 21) & 31, (i >> 16) & 31, (i >> 11) & 31, i & 0xFFFF, (i >> 1) & 0x3FF


def emulate(img, start, end, idx_reg, idx, aliases=()):
    """Execute instructions [start, end) with idx_reg (and its mr-copies) = idx. Returns ctr value."""
    regs = {idx_reg: idx}
    for r in aliases:
        regs[r] = idx
    ctr = None

    def g(r):
        if r not in regs:
            raise Unsupported(f"read of unknown r{r}")
        return regs[r]

    for a in range(start, end, 4):
        i = img.u32(a)
        op, rD, rA, rB, imm, xo = fields(i)
        if op == 15:  # addis / lis
            regs[rD] = ((g(rA) if rA else 0) + (sext16(imm) << 16)) & MASK32
        elif op == 14:  # addi / li
            regs[rD] = ((g(rA) if rA else 0) + sext16(imm)) & MASK32
        elif op == 24:  # ori (rA = rS | imm); ori r0,r0,0 is nop
            if i == 0x60000000:
                continue
            regs[rA] = g(rD) | imm
        elif op == 21:  # rlwinm rA, rS, SH, MB, ME
            sh, mb, me = (i >> 11) & 31, (i >> 6) & 31, (i >> 1) & 31
            regs[rA] = rotl32(g(rD), sh) & mask32(mb, me)
        elif op == 31:
            if xo == 23:   # lwzx
                regs[rD] = img.u32(((g(rA) if rA else 0) + g(rB)) & MASK32)
            elif xo == 87:  # lbzx
                regs[rD] = img.u8(((g(rA) if rA else 0) + g(rB)) & MASK32)
            elif xo == 279:  # lhzx
                regs[rD] = img.u16(((g(rA) if rA else 0) + g(rB)) & MASK32)
            elif xo == 343:  # lhax
                v = img.u16(((g(rA) if rA else 0) + g(rB)) & MASK32)
                regs[rD] = (v - 0x10000 if v & 0x8000 else v) & MASK32
            elif xo == 266:  # add
                regs[rD] = (g(rA) + g(rB)) & MASK32
            elif xo == 444:  # or / mr  (rA = rS | rB)
                regs[rA] = g(rD) | g(rB)
            elif xo == 467 and ((rA | (rB << 5)) == 9):  # mtctr
                ctr = g(rD)
            else:
                raise Unsupported(f"op31 xo={xo} at {a:#x}")
        elif op == 32:  # lwz
            regs[rD] = img.u32(((g(rA) if rA else 0) + sext16(imm)) & MASK32)
        elif 48 <= op <= 55 or op in (36, 37, 38, 44, 59, 63):
            continue  # FP loads/stores, integer stores, FP arithmetic: no GPR result we depend on
        else:
            raise Unsupported(f"op={op} at {a:#x}")
    if ctr is None:
        raise Unsupported("no mtctr")
    return ctr


def writes_reg(i, r):
    """Conservative: does instruction i write GPR r?"""
    op, rD, rA, rB, imm, xo = fields(i)
    if op in (14, 15, 32, 34, 40, 42):
        return rD == r
    if op in (24, 25, 26, 27, 28, 29, 21, 20, 23):
        return rA == r
    if op == 31:
        if xo in (444, 28, 60, 124, 316, 412, 476, 24, 536, 792, 824, 922, 954, 26):
            return rA == r
        if xo == 467:  # mtspr
            return False
        return rD == r
    return False


def scan(img, text_start, text_size, out, stats):
    for a in range(text_start, text_start + text_size, 4):
        if img.u32(a) != 0x4E800420:  # bctr
            continue
        # find mtctr just above
        bgt_addr = None
        cr = None
        default = None
        for k in range(1, 40):
            b = a - 4 * k
            i = img.u32(b)
            op = i >> 26
            if op == 16:  # bc
                bo, bi = (i >> 21) & 31, (i >> 16) & 31
                # bgt crN: bo=12 (branch if true), bi = 4*N+1 ; ble crN: bo=4, bi=4*N+1
                if bi % 4 == 1 and (bo & 0x1E) in (12, 4) and not (i & 1):
                    bgt_addr, cr = b, bi // 4
                    default = (b + sext16(i & 0xFFFC)) & MASK32 if not (i & 2) else (sext16(i & 0xFFFC)) & MASK32
                break
            if op == 18 or (op == 19 and ((i >> 1) & 0x3FF) in (16, 528)):
                break  # unrelated control flow
        if bgt_addr is None:
            stats["no_guard"] += 1
            continue
        # find cmplwi crN, rX, N above bgt
        idx_reg = count = None
        for k in range(1, 16):
            b = bgt_addr - 4 * k
            i = img.u32(b)
            if (i >> 26) == 10 and ((i >> 23) & 7) == cr:  # cmpli
                idx_reg, count = (i >> 16) & 31, (i & 0xFFFF) + 1
                break
            if (i >> 26) in (16, 18):
                break
        if idx_reg is None:
            stats["no_cmp"] += 1
            continue
        # index reg must survive until bctr (XenonRecomp switches on it)
        if any(writes_reg(img.u32(b), idx_reg) for b in range(bgt_addr + 4, a, 4)):
            stats["idx_clobbered"] += 1
            print(f"# warn: index r{idx_reg} clobbered before bctr at {a:#x}", file=sys.stderr)
            continue
        # registers that hold a copy of the index (mr rY, rX / mr rX, rY just before the guard)
        aliases = set()
        for b in range(bgt_addr - 4, bgt_addr - 4 * 8, -4):
            i = img.u32(b)
            op, rS, rA, rB, _, xo = fields(i)
            if (i >> 26) in (16, 18):
                break
            if op == 31 and xo == 444 and rS == rB:
                if rS == idx_reg:
                    aliases.add(rA)
                elif rA == idx_reg:
                    aliases.add(rS)
        aliases = {r for r in aliases
                   if not any(writes_reg(img.u32(b), r) for b in range(bgt_addr + 4, a, 4))}
        try:
            labels = [emulate(img, bgt_addr + 4, a, idx_reg, n, aliases) for n in range(count)]
        except (Unsupported, struct.error, IndexError) as e:
            stats["unsupported"] += 1
            print(f"# warn: {a:#x}: {e}", file=sys.stderr)
            continue
        if not all(text_start <= l < text_start + text_size for l in labels):
            stats["bad_target"] += 1
            print(f"# warn: {a:#x}: target outside section", file=sys.stderr)
            continue
        stats["ok"] += 1
        out.append(f"[[switch]]\nbase = 0x{bgt_addr + 4:X}\nr = {idx_reg}\ndefault = 0x{default:X}\nlabels = [\n"
                   + "".join(f"    0x{l:X},\n" for l in labels) + "]\n")


def main():
    img = Image(sys.argv[1])
    ranges = sys.argv[3:]
    out = ["# Generated by tools/scripts/switch_tables.py\n"]
    stats = {k: 0 for k in ("ok", "no_guard", "no_cmp", "idx_clobbered", "unsupported", "bad_target")}
    for j in range(0, len(ranges), 2):
        scan(img, int(ranges[j], 16), int(ranges[j + 1], 16), out, stats)
    open(sys.argv[2], "w").write("\n".join(out))
    print(stats)


if __name__ == "__main__":
    main()
