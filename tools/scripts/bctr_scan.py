"""Scan .text of a dumped image for bctr and print the preceding instructions (coarse decode)."""
import struct, sys, collections

BASE = 0x82000000

def name(insn):
    op = insn >> 26
    xo = (insn >> 1) & 0x3FF
    if op == 15: return "lis" if ((insn >> 16) & 31) == 0 else "addis"
    if op == 14: return "li" if ((insn >> 16) & 31) == 0 else "addi"
    if op == 21: return "rlwinm"
    if op == 32: return "lwz"
    if op == 34: return "lbz"
    if op == 40: return "lhz"
    if op == 11: return "cmpwi"
    if op == 10: return "cmplwi"
    if op == 16: return "bc"
    if op == 18: return "b"
    if op == 19 and xo == 528: return "bcctr"
    if op == 31:
        return {23: "lwzx", 87: "lbzx", 279: "lhzx", 266: "add", 467: "mtspr", 444: "or", 24: "slw",
                40: "subf", 343: "lhax", 339: "mfspr", 824: "srawi", 922: "extsh", 954: "extsb"}.get(xo, f"x31_{xo}")
    if op == 24: return "ori"
    return f"op{op}"

def main(img_path, text_start, text_size, show):
    d = open(img_path, "rb").read()
    start = text_start - BASE
    pats = collections.Counter()
    examples = {}
    for off in range(start, start + text_size, 4):
        insn = struct.unpack(">I", d[off:off + 4])[0]
        if insn == 0x4E800420:  # bctr
            seq = []
            for k in range(8, 0, -1):
                seq.append(name(struct.unpack(">I", d[off - 4 * k:off - 4 * k + 4])[0]))
            key = " ".join(seq)
            pats[key] += 1
            examples.setdefault(key, BASE + off)
    for key, n in pats.most_common(show):
        print(f"{n:6d}  {examples[key]:#x}  {key}")
    print("total bctr:", sum(pats.values()))

if __name__ == "__main__":
    main(sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3], 16), int(sys.argv[4]) if len(sys.argv) > 4 else 25)
