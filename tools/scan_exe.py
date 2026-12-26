"""List the external types, members and native functions a .NET assembly uses.

Reads metadata tables only (ECMA-335, partition II). Nothing is loaded or executed.
Usage: scan_exe.py ASSEMBLY REPORT
"""
import collections
import pathlib
import struct
import sys

CODED = {  # name: (tag bits, tables)
    "TDOR": (2, [0x02, 0x01, 0x1B]), "HC": (2, [0x04, 0x08, 0x17]),
    "HCA": (5, [6, 4, 1, 2, 8, 9, 10, 0, 0x0E, 0x17, 0x14, 0x11, 0x1A, 0x1B, 0x20, 0x23, 0x26, 0x27, 0x28, 0x2A, 0x2C, 0x2B]),
    "HFM": (1, [4, 8]), "HDS": (2, [2, 6, 0x20]), "MRP": (3, [2, 1, 0x1A, 6, 0x1B]),
    "HS": (1, [0x14, 0x17]), "MDOR": (1, [6, 10]), "MF": (1, [4, 6]),
    "CAT": (3, [6, 10]), "RS": (2, [0, 0x1A, 0x23, 1]),
}
# 2/4 = fixed width, S/G/B = heaps, tXX = row of table XX
SCHEMA = {
    0x00: "2 S G G G", 0x01: "RS S S", 0x02: "4 S S TDOR t04 t06", 0x03: "t04", 0x04: "2 S B",
    0x05: "t06", 0x06: "4 2 2 S B t08", 0x07: "t08", 0x08: "2 2 S", 0x09: "t02 TDOR", 0x0A: "MRP S B",
    0x0B: "2 HC B", 0x0C: "HCA CAT B", 0x0D: "HFM B", 0x0E: "2 HDS B", 0x0F: "2 4 t02", 0x10: "4 t04",
    0x11: "B", 0x12: "t02 t14", 0x13: "t14", 0x14: "2 S TDOR", 0x15: "t02 t17", 0x16: "t17", 0x17: "2 S B",
    0x18: "2 t06 HS", 0x19: "t02 MDOR MDOR", 0x1A: "S", 0x1B: "B", 0x1C: "2 MF S t1A", 0x1D: "4 t04",
    0x20: "4 2 2 2 2 4 B S S", 0x21: "4", 0x22: "4 4 4", 0x23: "2 2 2 2 4 B S S B",
}


class Metadata:
    def __init__(self, data):
        self.d = data
        pe = self.u32(0x3C)
        if data[:2] != b"MZ" or data[pe:pe + 4] != b"PE\0\0":
            sys.exit("not a Windows/.NET assembly")
        count, opt_size = self.u16(pe + 6), self.u16(pe + 20)
        opt = pe + 24
        dirs = opt + (112 if self.u16(opt) == 0x20B else 96)
        self.sections = [struct.unpack_from("<IIII", data, opt + opt_size + i * 40 + 8) for i in range(count)]
        cli_rva = self.u32(dirs + 14 * 8)
        if not cli_rva:
            sys.exit("not a .NET assembly")
        root = self.offset(self.u32(self.offset(cli_rva) + 8))
        p = root + 16 + self.u32(root + 12)
        streams = {}
        for _ in range(self.u16(p + 2)):
            off, _size = struct.unpack_from("<II", data, p + 4)
            end = data.index(b"\0", p + 12)
            streams[data[p + 12:end].decode()] = root + off
            p += 8 + ((end - (p + 12)) // 4 + 1) * 4
        self.strings = streams["#Strings"]
        self.read_tables(streams["#~"])

    def u16(self, o): return struct.unpack_from("<H", self.d, o)[0]
    def u32(self, o): return struct.unpack_from("<I", self.d, o)[0]

    def offset(self, rva):
        for vsize, va, rsize, raw in self.sections:
            if va <= rva < va + max(vsize, rsize):
                return raw + rva - va
        sys.exit("bad address in assembly")

    def text(self, i):
        o = self.strings + i
        return self.d[o:self.d.index(b"\0", o)].decode("utf-8", "replace")

    def read_tables(self, o):
        heaps, valid = self.d[o + 6], struct.unpack_from("<Q", self.d, o + 8)[0]
        p, rows = o + 24, collections.Counter()
        for t in range(64):
            if valid >> t & 1:
                rows[t] = self.u32(p)
                p += 4

        def width(c):
            if c in "24": return int(c)
            if c in "SGB": return 4 if heaps >> "SGB".index(c) & 1 else 2
            if c[0] == "t": return 4 if rows[int(c[1:], 16)] > 0xFFFF else 2
            bits, tables = CODED[c]
            return 4 if max(rows[t] for t in tables) >= 1 << (16 - bits) else 2

        self.t = collections.defaultdict(list)
        for t in range(64):
            if not rows[t]: continue
            if t not in SCHEMA:
                if t < 0x23: sys.exit(f"unsupported metadata table {t:#x}")
                break
            widths = [width(c) for c in SCHEMA[t].split()]
            fmt = "<" + "".join("H" if w == 2 else "I" for w in widths)
            size = sum(widths)
            self.t[t] = [struct.unpack_from(fmt, self.d, p + i * size) for i in range(rows[t])]
            p += size * rows[t]

    def type_ref(self, i):
        """Return (assembly, full type name) for a 1-based TypeRef row."""
        scope, name, ns = self.t[1][i - 1]
        name = self.text(name)
        tag, row = scope & 3, scope >> 2
        if tag == 3:
            asm, outer = self.type_ref(row)
            return asm, f"{outer}+{name}"
        asm = self.text(self.t[0x23][row - 1][6]) if tag == 2 else "?"
        return asm, f"{self.text(ns)}.{name}".lstrip(".")


def main(path, report):
    m = Metadata(pathlib.Path(path).read_bytes())
    refs = [self_row for self_row in m.t[0x23]]
    names = [m.text(r[6]) for r in refs]
    types, generic = collections.defaultdict(lambda: collections.defaultdict(set)), 0
    for i in range(1, len(m.t[1]) + 1):
        asm, name = m.type_ref(i)
        types[asm][name]
    for parent, name, _ in m.t[0x0A]:
        if parent & 7 == 1:
            asm, t = m.type_ref(parent >> 3)
            types[asm][t].add(m.text(name))
        else:
            generic += 1
    native = collections.defaultdict(set)
    for _, _, name, mod in m.t[0x1C]:
        native[m.text(m.t[0x1A][mod - 1][0])].add(m.text(name))
    kind = "XNA" if any(n.startswith("Microsoft.Xna") for n in names) else "FNA" if "FNA" in names else "unknown"
    print(f"framework: {kind}; references Steamworks.NET: {'yes' if 'Steamworks.NET' in names else 'no'}")
    for asm in sorted(types):
        print(f"{asm:36} {len(types[asm]):4} types {sum(map(len, types[asm].values())):5} members")
    for mod in sorted(native):
        print(f"native {mod:29} {len(native[mod]):4} functions")
    print(f"members on generic or array types, not listed: {generic}")
    with open(report, "w", encoding="utf-8") as f:
        for asm in sorted(types):
            f.write(f"[{asm}]\n")
            for t in sorted(types[asm]):
                f.write(f"{t}: {', '.join(sorted(types[asm][t]))}\n")
            f.write("\n")
        for mod in sorted(native):
            f.write(f"[native {mod}]\n" + "\n".join(sorted(native[mod])) + "\n\n")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
