"""Extract Xbox 360 D3D shader containers from a file (same detection as XenosRecomp) into
individual files, and report which ones contain microcode captured at runtime.

usage: extract_containers.py <input file> <output dir> <captured shader dir>
"""
import pathlib, struct, sys


def main():
    data = pathlib.Path(sys.argv[1]).read_bytes()
    out = pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    captured = {p.stem: p.read_bytes() for p in pathlib.Path(sys.argv[3]).glob("*.bin")}

    i, n, count = 0, len(data), 0
    while i + 0x24 < n:
        flags, vsize, psize, _, ctab, dtab, soff, f1c, f20 = struct.unpack_from(">9I", data, i)
        size = vsize + psize
        if (flags & 0xFFFFFF00) == 0x102A1100 and size <= n - i and f1c == 0 and f20 == 0 and size > 0x24:
            blob = data[i:i + size]
            kind = "ps" if flags & 1 else "vs"
            # Shader header at shaderOffset: physicalOffset, size (microcode in the physical part)
            phys_off = mcode_size = 0
            if soff + 8 <= vsize:
                phys_off, mcode_size = struct.unpack_from(">II", blob, soff)
            mcode = blob[vsize + phys_off: vsize + phys_off + mcode_size]
            match = [k for k, v in captured.items() if v and mcode and (v == mcode or v in blob)]
            name = f"{i:08X}_{kind}.bin"
            (out / name).write_bytes(blob)
            print(f"{name} size=0x{size:X} microcode=0x{mcode_size:X} {'<= ' + ','.join(match) if match else ''}")
            count += 1
            i += size
        else:
            i += 4
    print(f"{count} containers")


if __name__ == "__main__":
    main()
