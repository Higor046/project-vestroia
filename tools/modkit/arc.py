"""The game's archive (game\\media\\d00.bin = index, d00.arc = data), for making mods (docs/MODDING.md).

    arc.py list [pattern ...]                 names in the archive (patterns: * and ?, case ignored), with sizes
    arc.py info <name>                        where an entry is and whether it is packed
    arc.py extract <pattern ...> [--out dir]  the entries, unpacked, as the game reads them (default: mods\\_extracted)

Unpacking (XMemCompress/LZX) is done by the game itself: build\\Bakugan.exe --archive-extract. A file you
change goes in mods\\<your mod>\\files\\ with the same path; the game takes it unpacked.
Options: --game <folder with media\\> (default: game\\ of this checkout), --exe <Bakugan.exe>.
"""
import argparse
import fnmatch
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
PACKED = 0x0FF512EE


def read_index(media):
    with open(os.path.join(media, "d00.bin"), "rb") as f:
        index = f.read()
    if len(index) < 0x20 or index[:4] != b"PAA\0":
        sys.exit("d00.bin is not the index of the game's archive")
    count, records, offsets = struct.unpack_from(">III", index, 8)
    entries = []
    for i in range(count):
        name_at, size = struct.unpack_from(">II", index, records + i * 16)
        end = index.index(b"\0", name_at)
        name = index[name_at:end].decode("ascii", "replace")
        offset, = struct.unpack_from(">I", index, offsets + i * 4)
        entries.append((name, offset, size))
    return entries


def last_of_each(entries):
    """The game uses the last entry of each name (menu images come as Japanese, then English)."""
    names = {}
    for name, offset, size in entries:
        names[name.lower()] = (name, offset, size)
    return sorted(names.values(), key=lambda e: e[0].lower())


def matches(name, patterns):
    return not patterns or any(fnmatch.fnmatch(name.lower(), p.lower().replace("\\", "/")) for p in patterns)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=["list", "info", "extract"])
    parser.add_argument("names", nargs="*")
    parser.add_argument("--game", default=os.path.join(ROOT, "game"))
    parser.add_argument("--exe", default=os.path.join(ROOT, "build", "Bakugan.exe"))
    parser.add_argument("--out", default=os.path.join(ROOT, "mods", "_extracted"))
    args = parser.parse_args()
    media = os.path.join(args.game, "media")
    entries = last_of_each(read_index(media))

    if args.command == "list":
        shown = [e for e in entries if matches(e[0], args.names)]
        for name, _, size in shown:
            print(f"{size:>12,}  {name}")
        print(f"{len(shown)} of {len(entries)} files")
        return 0

    if args.command == "info":
        if len(args.names) != 1:
            sys.exit("info: one name")
        found = [e for e in entries if e[0].lower() == args.names[0].lower().replace("\\", "/")]
        if not found:
            sys.exit(f"not in the archive: {args.names[0]}")
        name, offset, size = found[0]
        with open(os.path.join(media, "d00.arc"), "rb") as f:
            f.seek(offset)
            head = f.read(48)
        packed = len(head) == 48 and struct.unpack_from(">I", head, 0)[0] == PACKED
        print(f"name:     {name}")
        print(f"offset:   0x{offset:08X} in d00.arc")
        print(f"size:     {size:,} bytes" + (f" packed, {struct.unpack_from('>I', head, 28)[0]:,} unpacked" if packed else ""))
        print(f"mod path: mods\\<your mod>\\files\\{name.replace('/', os.sep)}")
        return 0

    # extract
    if not args.names:
        sys.exit("extract: give at least one name or pattern (e.g. \"spani/title/*\")")
    wanted = [e[0] for e in entries if matches(e[0], args.names)]
    if not wanted:
        sys.exit("nothing matches")
    if not os.path.exists(args.exe):
        sys.exit(f"{args.exe} not found: build the game first (build.cmd)")
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False, encoding="ascii") as f:
        f.write("\n".join(wanted) + "\n")
        listing = f.name
    try:
        os.makedirs(args.out, exist_ok=True)
        # The game writes to this console itself (GUI program attached to it).
        done = subprocess.run([args.exe, "--archive-extract", media, args.out, listing])
    finally:
        os.remove(listing)
    print(f"-> {args.out}")
    return done.returncode


if __name__ == "__main__":
    sys.exit(main())
