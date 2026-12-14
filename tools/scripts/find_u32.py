"""Find big-endian u32 values in the dumped image: find_u32.py image.bin VALUE[,VALUE...]"""
import struct, sys

BASE = 0x82000000
d = open(sys.argv[1], "rb").read()
for v in sys.argv[2].split(","):
    needle = struct.pack(">I", int(v, 16))
    pos = d.find(needle)
    hits = []
    while pos != -1 and len(hits) < 20:
        if pos % 4 == 0:
            hits.append(BASE + pos)
        pos = d.find(needle, pos + 1)
    print(v, " ".join(f"{h:08X}" for h in hits))
