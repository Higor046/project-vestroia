"""List shader containers found by XenosRecomp's scan heuristic in a file, with basic sanity info.

usage: list_containers.py <file>
"""
import pathlib, struct, sys
import xxhash


def main():
    data = pathlib.Path(sys.argv[1]).read_bytes()
    i, n = 0, len(data)
    while i + 0x24 < n:
        flags, vsize, psize, _, _, _, _, f1c, f20 = struct.unpack_from(">9I", data, i)
        size = vsize + psize
        if (flags & 0xFFFFFF00) == 0x102A1100 and size <= n - i and f1c == 0 and f20 == 0:
            h = xxhash.xxh3_64_intdigest(data[i:i + size])
            words = struct.unpack_from(">12I", data, i)
            print(f"{h:016X} off=0x{i:X} flags=0x{flags:08X} vsize=0x{vsize:X} psize=0x{psize:X} "
                  + " ".join(f"{w:08X}" for w in words[3:12]))
            i += size
        else:
            i += 4


if __name__ == "__main__":
    main()
