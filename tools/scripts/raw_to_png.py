"""Convert a raw 8-bit plane dump to a grayscale PNG (no dependencies).

usage: raw_to_png.py <in.bin> <out.png> <width> <height> [pitch]
"""
import struct, sys, zlib


def main():
    src, dst, w, h = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
    pitch = int(sys.argv[5]) if len(sys.argv) > 5 else w
    data = open(src, "rb").read()
    rows = b"".join(b"\x00" + data[y * pitch:y * pitch + w].ljust(w, b"\x00") for y in range(h))

    def chunk(tag, payload):
        c = tag + payload
        return struct.pack(">I", len(payload)) + c + struct.pack(">I", zlib.crc32(c) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 0, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b"")
    open(dst, "wb").write(png)


if __name__ == "__main__":
    main()
