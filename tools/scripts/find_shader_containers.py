"""Scan files for Xbox 360 D3D shader containers (flags 0x102A11xx) and check whether the
microcode captured at runtime (userdata/shaders/*.bin) is found inside them.

usage: find_shader_containers.py <captured shader dir> <file>...
"""
import pathlib, struct, sys


def scan(data):
    found = []
    i = 0
    n = len(data)
    while i + 0x24 < n:
        flags = struct.unpack_from(">I", data, i)[0]
        if flags & 0xFFFFFF00 == 0x102A1100:
            vsize, psize = struct.unpack_from(">II", data, i + 0x10)[0], 0
            # ShaderContainer: flags, virtualOffset?, ... see XenosRecomp/shader.h
            found.append(i)
        i += 4
    return found


def main():
    captured = {p.name: p.read_bytes() for p in pathlib.Path(sys.argv[1]).glob("*.bin")}
    files = [pathlib.Path(f) for f in sys.argv[2:]]
    blobs = {f: f.read_bytes() for f in files}
    for f, data in blobs.items():
        print(f"{f.name}: {len(scan(data))} container signatures")
    print()
    for name, code in sorted(captured.items()):
        where = [f.name for f, data in blobs.items() if data.find(code) >= 0]
        print(f"{name} ({len(code)} bytes): {'found in ' + ', '.join(where) if where else 'NOT found'}")


if __name__ == "__main__":
    main()
