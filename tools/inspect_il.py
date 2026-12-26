"""Show native signatures, struct layouts and the calls and constants of chosen methods. Reads metadata only.

Usage: inspect_il.py ASSEMBLY native MODULE
       inspect_il.py ASSEMBLY struct NAME...
       inspect_il.py ASSEMBLY method TYPE [METHOD]
"""
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from scan_exe import Metadata

PRIM = dict(zip(range(1, 15), "void bool char i1 u1 i2 u2 i4 u4 i8 u8 r4 r8 string".split())) | {0x18: "iptr", 0x19: "uptr", 0x1C: "object"}
SHORT = {*range(0x0E, 0x14), 0x1F, *range(0x2B, 0x38), 0xDE}
LONG = {0x20, 0x22, 0x27, 0x28, 0x29, *range(0x38, 0x45), 0x6F, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x79, 0x7B, 0x7C, 0x7D,
        0x7E, 0x7F, 0x80, 0x81, 0x8C, 0x8D, 0x8F, 0xA3, 0xA4, 0xA5, 0xC2, 0xC6, 0xD0, 0xDD}
FE_LONG, FE_SHORT = {6, 7, 0x15, 0x16, 0x1C}, {9, 10, 11, 12, 13, 14}


class Image(Metadata):
    def __init__(self, data):
        super().__init__(data)
        root = self.offset(self.u32(self.offset(self.u32(self.u32(0x3C) + 24 + (112 if self.u16(self.u32(0x3C) + 24) == 0x20B else 96) + 112)) + 8))
        p = root + 16 + self.u32(root + 12)
        for _ in range(self.u16(p + 2)):
            off = self.u32(p + 4)
            end = data.index(b"\0", p + 12)
            name = data[p + 12:end].decode()
            if name == "#Blob": self.blobs = root + off
            if name == "#US": self.us = root + off
            p += 8 + ((end - (p + 12)) // 4 + 1) * 4

    def packed(self, o):
        b = self.d[o]
        if b < 0x80: return b, o + 1
        if b < 0xC0: return (b & 63) << 8 | self.d[o + 1], o + 2
        return (b & 31) << 24 | self.d[o + 1] << 16 | self.d[o + 2] << 8 | self.d[o + 3], o + 4

    def tdor(self, v):
        t, r = v & 3, v >> 2
        if t == 1: return self.type_ref(r)[1].split(".")[-1]
        if t == 0: return self.text(self.t[2][r - 1][1])
        return "spec"

    def sig(self, o):
        e = self.d[o]
        o += 1
        if e in PRIM: return PRIM[e], o
        if e in (0x0F, 0x10, 0x1D):
            s, o = self.sig(o)
            return s + {0x0F: "*", 0x10: "&", 0x1D: "[]"}[e], o
        if e in (0x11, 0x12):
            v, o = self.packed(o)
            return self.tdor(v), o
        if e in (0x1F, 0x20):
            _, o = self.packed(o)
            return self.sig(o)
        if e in (0x13, 0x1E):
            v, o = self.packed(o)
            return f"T{v}", o
        if e == 0x15:
            s, o = self.sig(o)
            n, o = self.packed(o)
            a = []
            for _ in range(n):
                x, o = self.sig(o)
                a.append(x)
            return f"{s}<{','.join(a)}>", o
        return f"?{e:x}", o

    def method_sig(self, blob):
        _, o = self.packed(self.blobs + blob)
        flags = self.d[o]
        o += 1
        if flags & 0x10: _, o = self.packed(o)
        n, o = self.packed(o)
        ret, o = self.sig(o)
        args = []
        for _ in range(n):
            a, o = self.sig(o)
            args.append(a)
        return ret, args

    def span(self, i, col, table):
        rows = self.t[2]
        return range(rows[i][col] - 1, rows[i + 1][col] - 1 if i + 1 < len(rows) else len(self.t[table]))

    def token(self, v):
        t, r = v >> 24, v & 0xFFFFFF
        if t == 0x70:
            n, o = self.packed(self.us + r)
            return repr(self.d[o:o + n - 1].decode("utf-16le", "replace"))
        if t in (4, 6):
            col, tab = (4, 4) if t == 4 else (5, 6)
            own = next((self.text(self.t[2][i][1]) for i in range(len(self.t[2])) if r - 1 in self.span(i, col, tab)), "?")
            return f"{own}::{self.text(self.t[t][r - 1][1 if t == 4 else 3])}"
        if t == 0x0A:
            parent, name, _ = self.t[10][r - 1]
            own = self.type_ref(parent >> 3)[1].split(".")[-1] if parent & 7 == 1 else "generic"
            return f"{own}::{self.text(name)}"
        if t in (1, 2): return self.tdor(r << 2 | (t == 1))
        return f"{v:08x}"

    def body(self, rva):
        o = self.offset(rva)
        if self.d[o] & 3 == 2: size, o = self.d[o] >> 2, o + 1
        else: size, o = self.u32(o + 4), o + 12
        end = o + size
        while o < end:
            op = self.d[o]
            o += 1
            if op == 0xFE:
                op2 = self.d[o]
                o += 1
                if op2 in FE_LONG: o += 4
                elif op2 in FE_SHORT: o += 2
                elif op2 == 0x12: o += 1
            elif op == 0x45: o += 4 + 4 * self.u32(o)
            elif op in (0x21, 0x23): o += 8
            elif op in SHORT:
                if op == 0x1F: yield "const", self.d[o]
                o += 1
            elif op in LONG:
                v = self.u32(o)
                o += 4
                if op == 0x20: yield "const", v
                elif op == 0x72: yield "string", self.token(v)
                elif op in (0x28, 0x6F, 0x73): yield "call", self.token(v)
                elif op in (0x7B, 0x7D, 0x7E, 0x80): yield "field", self.token(v)
                elif op == 0x8D: yield "newarr", self.token(v)


def main(path, mode, *names):
    m = Image(pathlib.Path(path).read_bytes())
    if mode == "native":
        for _, fwd, name, mod in m.t[0x1C]:
            if m.text(m.t[0x1A][mod - 1][0]) != names[0]: continue
            row = m.t[6][(fwd >> 1) - 1]
            ret, args = m.method_sig(row[4])
            params = {p[1]: m.text(p[2]) for p in m.t[8][row[5] - 1:row[5] - 1 + len(args) + 1]}
            print(f"{ret} {m.text(name)}({', '.join(a + ' ' + params.get(i + 1, '') for i, a in enumerate(args))})")
        return
    for i, row in enumerate(m.t[2]):
        name = m.text(row[1])
        if mode == "struct" and name in names:
            f = []
            for k in m.span(i, 4, 4):
                _, o = m.packed(m.blobs + m.t[4][k][2])
                f.append(f"{m.sig(o + 1)[0]} {m.text(m.t[4][k][1])}")
            print(f"{name}: {'; '.join(f)}")
        if mode == "method" and name == names[0]:
            for k in m.span(i, 5, 6):
                meth = m.t[6][k]
                if len(names) > 1 and m.text(meth[3]) != names[1] or not meth[0]: continue
                ret, args = m.method_sig(meth[4])
                print(f"{name}::{m.text(meth[3])}({', '.join(args)}) -> {ret}")
                print("   ", "; ".join(f"{a} {b}" for a, b in m.body(meth[0])))


if __name__ == "__main__":
    if len(sys.argv) < 4: sys.exit(__doc__)
    main(*sys.argv[1:])
