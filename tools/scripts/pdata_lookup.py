"""Look up .pdata entries (function start + length) around given addresses in a dumped image."""
import struct, sys

BASE = 0x82000000
PDATA, PDATA_SIZE = 0x820F5800, 0x25988


def entries(d):
    for off in range(PDATA - BASE, PDATA - BASE + PDATA_SIZE, 8):
        begin, data = struct.unpack(">II", d[off:off + 8])
        if begin == 0:
            continue
        yield begin, ((data >> 8) & 0x3FFFFF) * 4


def main():
    d = open(sys.argv[1], "rb").read()
    ents = sorted(entries(d))
    print("pdata entries:", len(ents))
    for a in sys.argv[2].split(","):
        addr = int(a, 16)
        prev = [e for e in ents if e[0] <= addr]
        nxt = [e for e in ents if e[0] > addr]
        p = prev[-1] if prev else None
        n = nxt[0] if nxt else None
        if p:
            covered = p[0] <= addr < p[0] + p[1]
            print(f"{addr:#x}: pdata {p[0]:#x}+{p[1]:#x} (covers={covered}); next pdata {n[0]:#x}" if n else "")


if __name__ == "__main__":
    main()
