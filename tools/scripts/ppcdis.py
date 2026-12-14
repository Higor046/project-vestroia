"""Disassemble the dumped image around addresses: dis.py image.bin addr [before] [after] ..."""
import sys
import capstone

BASE = 0x82000000

def main():
    d = open(sys.argv[1], "rb").read()
    before = int(sys.argv[3]) if len(sys.argv) > 3 else 16
    after = int(sys.argv[4]) if len(sys.argv) > 4 else 2
    md = capstone.Cs(capstone.CS_ARCH_PPC, capstone.CS_MODE_32 | capstone.CS_MODE_BIG_ENDIAN)
    md.skipdata = True
    for a in sys.argv[2].split(","):
        addr = int(a, 16)
        s = addr - 4 * before
        code = d[s - BASE: addr + 4 * (after + 1) - BASE]
        print(f"---- {addr:#x}")
        for i in md.disasm(code, s):
            mark = "=>" if i.address == addr else "  "
            print(f"{mark} {i.address:08x}  {i.mnemonic:8s} {i.op_str}")

if __name__ == "__main__":
    main()
