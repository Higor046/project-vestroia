"""Decode a Xenos 2D texture (base level) from a raw guest physical memory dump to PNG.

usage: xenos_texture.py <phys.bin> <out.png> <base_hex> <width> <height> <pitch> <fmt: dxt1|dxt5|8888>
                        [endian 0..3] [tiled 0|1]
Tiling formula: xenia/gpu/texture_address.h (Tiled2D / TiledCombine).
"""
import struct, sys, zlib


def tiled_combine(oib, bank, pipe, y_lsb):
    return ((y_lsb << 4) | (pipe << 6) | (bank << 11) | (oib & 0xF) | (((oib >> 4) & 1) << 5)
            | (((oib >> 5) & 7) << 8) | ((oib >> 8) << 12))


def tiled2d(x, y, pitch_aligned, bpb_log2):
    outer = (((y >> 5) * (pitch_aligned >> 5)) + (x >> 5)) << 6
    inner = (((y >> 1) & 7) << 3) | (x & 7)
    oib = (outer | inner) << bpb_log2
    bank = (y >> 4) & 1
    pipe = ((x >> 3) & 3) ^ (((y >> 3) & 1) << 1)
    return tiled_combine(oib, bank, pipe, y & 1)


def swap(b, endian):
    if endian == 1:   # 8in16
        return bytes(b[i ^ 1] for i in range(len(b)))
    if endian == 2:   # 8in32
        return bytes(b[(i & ~3) | (3 - (i & 3))] for i in range(len(b)))
    if endian == 3:   # 16in32
        return bytes(b[(i & ~3) | ((i + 2) & 3)] for i in range(len(b)))
    return bytes(b)


def rgb565(c):
    return (((c >> 11) & 31) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31)


def dxt_color(blk):  # 8 bytes, little-endian after swap
    c0, c1, idx = struct.unpack('<HHI', blk)
    p0, p1 = rgb565(c0), rgb565(c1)
    if c0 > c1:
        pal = [p0, p1, tuple((2 * a + b) // 3 for a, b in zip(p0, p1)), tuple((a + 2 * b) // 3 for a, b in zip(p0, p1))]
    else:
        pal = [p0, p1, tuple((a + b) // 2 for a, b in zip(p0, p1)), (0, 0, 0)]
    return [pal[(idx >> (2 * i)) & 3] for i in range(16)]


def png(path, w, h, rgb):
    rows = b''.join(b'\x00' + bytes(rgb[y * w * 3:(y + 1) * w * 3]) for y in range(h))
    def chunk(t, d):
        c = t + d
        return struct.pack('>I', len(d)) + c + struct.pack('>I', zlib.crc32(c) & 0xFFFFFFFF)
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
                           + chunk(b'IDAT', zlib.compress(rows, 6)) + chunk(b'IEND', b''))


def main():
    a = sys.argv
    mem = open(a[1], 'rb')
    base, w, h, pitch, fmt = int(a[3], 16), int(a[4]), int(a[5]), int(a[6]), a[7]
    endian = int(a[8]) if len(a) > 8 else 1
    tiled = int(a[9]) if len(a) > 9 else 1
    block = 4 if fmt.startswith('dxt') else 1
    bpb = {'dxt1': 8, 'dxt5': 16, '8888': 4}[fmt]
    bpb_log2 = bpb.bit_length() - 1
    bw, bh = (w + block - 1) // block, (h + block - 1) // block
    pitch_blocks = (pitch // block + 31) & ~31
    mem.seek(base)
    data = mem.read(pitch_blocks * ((bh + 31) & ~31) * bpb + 0x10000)
    out = bytearray(w * h * 3)
    for by in range(bh):
        for bx in range(bw):
            off = tiled2d(bx, by, pitch_blocks, bpb_log2) if tiled else (by * pitch_blocks + bx) * bpb
            blk = swap(data[off:off + bpb], endian)
            if fmt == '8888':
                px = [(blk[1], blk[2], blk[3])]  # ARGB
            elif fmt == 'dxt1':
                px = dxt_color(blk)
            else:
                px = dxt_color(blk[8:16])
            for i, c in enumerate(px):
                x, y = bx * block + (i % block), by * block + (i // block)
                if x < w and y < h:
                    out[(y * w + x) * 3:(y * w + x) * 3 + 3] = bytes(c)
    png(a[2], w, h, out)


if __name__ == '__main__':
    main()
