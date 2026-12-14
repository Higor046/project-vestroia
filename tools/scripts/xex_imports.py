"""List XEX imports (library, ordinal, name, kind, slot/thunk address).

usage: xex_imports.py default.xex xboxkrnl_table.inc xam_table.inc [--vars]
Emits C++ table rows for variable imports when --vars is given.
"""
import re, struct, sys


def load_table(path):
    t = {}
    for m in re.finditer(r"XE_EXPORT\(\w+,\s*0x([0-9A-Fa-f]+),\s*(\w+),\s*(\w+)\)", open(path).read()):
        t[int(m.group(1), 16)] = (m.group(2), m.group(3))
    return t


def main():
    d = open(sys.argv[1], "rb").read()
    tables = {"xboxkrnl.exe": load_table(sys.argv[2]), "xam.xex": load_table(sys.argv[3])}
    nhdr = struct.unpack(">I", d[20:24])[0]
    hdrs = dict(struct.unpack(">II", d[24 + i * 8:32 + i * 8]) for i in range(nhdr))
    o = hdrs[0x000103FF]
    _, strsize, nlibs = struct.unpack(">III", d[o:o + 12])
    names = []
    p = o + 12
    for _ in range(nlibs):
        s = d[p:d.index(b"\0", p)].decode()
        names.append(s)
        p += ((len(s) + 1) + 3) & ~3
    lib = o + 12 + strsize
    # Record data is stored in the (encrypted) image; the header only has thunk VAs.
    # Ordinals come from the record values, so read them from the runtime image instead:
    # here we just print the record VAs per library for the loader to resolve.
    rows = []
    for li in range(nlibs):
        size = struct.unpack(">I", d[lib:lib + 4])[0]
        name_idx, count = struct.unpack(">HH", d[lib + 0x24:lib + 0x28])
        recs = struct.unpack(f">{count}I", d[lib + 0x28:lib + 0x28 + 4 * count])
        rows.append((names[name_idx], recs))
        lib += size
    for libname, recs in rows:
        print(f"{libname}: {len(recs)} records, first {recs[0]:#x} last {recs[-1]:#x}")

    if len(sys.argv) > 4:
        # image.bin as written by xexdump: type-0 records were byteswapped in place (now LE)
        img = open(sys.argv[4], "rb").read()
        for libname, recs in rows:
            for va in recs:
                raw = img[va - 0x82000000:va - 0x82000000 + 4]
                if raw == b"\x60\x00\x00\x00":
                    continue  # function thunk (replaced by nops)
                v = struct.unpack("<I", raw)[0]
                ordinal = v & 0xFFFF
                nm, kind = tables[libname].get(ordinal, (f"ord_{ordinal:X}", "?"))
                if kind != "kFunction":
                    print(f"VAR {libname} {ordinal:#06x} {nm:32s} slot={va:#x}")


if __name__ == "__main__":
    main()
