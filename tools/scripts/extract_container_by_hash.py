"""Extract shader containers whose XXH3-64 hash (as XenosRecomp computes it) matches.

usage: extract_container_by_hash.py <input file> <out dir> HASH[,HASH...]
"""
import pathlib, struct, sys
import xxhash


def main():
    data = pathlib.Path(sys.argv[1]).read_bytes()
    out = pathlib.Path(sys.argv[2])
    wanted = {int(h, 16) for h in sys.argv[3].split(",")}
    i, n = 0, len(data)
    while i + 0x24 < n:
        flags, vsize, psize, _, _, _, _, f1c, f20 = struct.unpack_from(">9I", data, i)
        size = vsize + psize
        if (flags & 0xFFFFFF00) == 0x102A1100 and size <= n - i and f1c == 0 and f20 == 0:
            h = xxhash.xxh3_64_intdigest(data[i:i + size])
            if h in wanted:
                d = out / f"{h:016X}"
                d.mkdir(parents=True, exist_ok=True)
                (d / "shader.bin").write_bytes(data[i:i + size])
                print(f"{h:016X} at 0x{i:X} size 0x{size:X} -> {d}")
            i += size
        else:
            i += 4


if __name__ == "__main__":
    main()
