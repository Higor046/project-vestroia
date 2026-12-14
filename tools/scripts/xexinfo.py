"""Dump basic XEX2 header info (format, base, entry, imports, PE sections if plaintext)."""
import struct, sys

HDR_NAMES = {
    0x000003FF: "FILE_FORMAT_INFO", 0x00010201: "IMAGE_BASE_ADDRESS", 0x00010100: "ENTRY_POINT",
    0x000103FF: "IMPORT_LIBRARIES", 0x00018002: "EXECUTION_INFO", 0x000183FF: "ORIGINAL_PE_NAME",
    0x00020104: "TLS_INFO", 0x00020200: "DEFAULT_STACK_SIZE", 0x00040006: "GAME_RATINGS",
    0x000E10402: "XBOX_INFO",
}

def main(path):
    d = open(path, "rb").read()
    magic, mod_flags, pe_off, _, sec_off, nhdr = struct.unpack(">4sIIIII", d[:24])
    print(f"magic={magic} module_flags={mod_flags:#x} pe_data_offset={pe_off:#x} security_offset={sec_off:#x} headers={nhdr}")
    hdrs = {}
    for i in range(nhdr):
        key, val = struct.unpack(">II", d[24 + i * 8: 32 + i * 8])
        hdrs[key] = val
        print(f"  hdr {key:#010x} {HDR_NAMES.get(key, '?'):20s} {val:#x}")
    if 0x000003FF in hdrs:
        o = hdrs[0x000003FF]
        size, enc, comp = struct.unpack(">IHH", d[o:o + 8])
        print(f"file_format: info_size={size} encryption={enc} compression={comp}  (enc 0=none 1=normal; comp 0=none 1=basic 2=normal(LZX) 3=delta)")
    sec = sec_off
    hdr_size, image_size = struct.unpack(">II", d[sec:sec + 8])
    load_addr = struct.unpack(">I", d[sec + 0x110:sec + 0x114])[0]
    print(f"security: header_size={hdr_size:#x} image_size={image_size:#x} load_address={load_addr:#x}")
    if 0x00010100 in hdrs:
        print(f"entry_point={hdrs[0x00010100]:#x}")
    if 0x000103FF in hdrs:
        o = hdrs[0x000103FF]
        total, strsize, nlibs = struct.unpack(">III", d[o:o + 12])
        strs = d[o + 12:o + 12 + strsize].split(b"\0")
        print("imports libs:", [s.decode() for s in strs if s])
    if 0x00018002 in hdrs:
        o = hdrs[0x00018002]
        media, ver, basever, title = struct.unpack(">IIII", d[o:o + 16])
        print(f"title_id={title:#010x} version={ver:#x}")

if __name__ == "__main__":
    main(sys.argv[1])
