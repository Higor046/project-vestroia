"""Locate MSVC-PPC register save/restore helpers in a dumped X360 image by signature."""
import struct, sys

BASE = 0x82000000

SIGS = {
    # name: list of big-endian words at function start
    "savegprlr_14": [0xF9C1FF68, 0xF9E1FF70],          # std r14,-0x98(r1); std r15,-0x90(r1)
    "restgprlr_14": [0xE9C1FF68, 0xE9E1FF70],          # ld  r14,-0x98(r1); ld  r15,-0x90(r1)
    "savefpr_14":   [0xD9CCFF70, 0xD9ECFF78],          # stfd f14,-0x90(r12); stfd f15,-0x88(r12)
    "restfpr_14":   [0xC9CCFF70, 0xC9ECFF78],          # lfd  f14,-0x90(r12); lfd  f15,-0x88(r12)
    "savevmx_14":   [0x3960FEE0, 0x7DCB61CE],          # li r11,-0x120; stvx v14,r11,r12
    "restvmx_14":   [0x3960FEE0, 0x7DCB60CE],          # li r11,-0x120; lvx  v14,r11,r12
    "savevmx_64":   [0x3960FC00, 0x100B61CB],          # li r11,-0x400; stvx128 v64,r11,r12
    "restvmx_64":   [0x3960FC00, 0x100B60CB],          # li r11,-0x400; lvx128  v64,r11,r12
}


def main(path, text_start, text_size):
    d = open(path, "rb").read()
    s = text_start - BASE
    words = struct.unpack(f">{text_size // 4}I", d[s:s + (text_size // 4) * 4])
    for name, sig in SIGS.items():
        hits = [text_start + 4 * k for k in range(len(words) - len(sig))
                if words[k] == sig[0] and words[k + 1:k + len(sig)] == tuple(sig[1:])]
        print(f"{name:14s} " + (", ".join(f"0x{h:X}" for h in hits) if hits else "NOT FOUND"))


if __name__ == "__main__":
    main(sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3], 16))
