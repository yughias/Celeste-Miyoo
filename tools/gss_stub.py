"""Write C stubs and a linker version script for the GSSAPI symbols that a 32-bit ARM library needs.

Usage: gss_stub.py LIBRARY OUT.c OUT.map
"""
import collections
import pathlib
import struct
import sys


def needed(data):
    """Yield (symbol, version) for every undefined dynamic symbol with a version."""
    if data[:6] != b"\x7fELF\x01\x01":
        sys.exit("expected a 32-bit little-endian ELF file")
    (at,), (size, count) = struct.unpack_from("<I", data, 32), struct.unpack_from("<HH", data, 46)
    sections = [struct.unpack_from("<10I", data, at + i * size) for i in range(count)]
    kind = {s[1]: s for s in sections}
    symbols, versions, needs = kind[11], kind[0x6FFFFFFF], kind[0x6FFFFFFE]

    def text(section, offset):
        start = sections[section[6]][4] + offset
        return data[start:data.index(b"\0", start)].decode()

    names, pos = {}, needs[4]
    for _ in range(needs[7]):  # one entry per library, each with a chain of versions
        _, n, _, first, following = struct.unpack_from("<HHIII", data, pos)
        v = pos + first
        for _ in range(n):
            _, _, index, name, step = struct.unpack_from("<IHHII", data, v)
            names[index & 0x7FFF] = text(needs, name)
            v += step
        pos += following
    for i in range(symbols[5] // 16):
        name, _, _, _, _, section = struct.unpack_from("<IIIBBH", data, symbols[4] + i * 16)
        version = struct.unpack_from("<H", data, versions[4] + i * 2)[0] & 0x7FFF
        if section == 0 and version in names:
            yield text(symbols, name), names[version]


groups = collections.defaultdict(set)
for name, version in needed(pathlib.Path(sys.argv[1]).read_bytes()):
    if name.startswith(("gss_", "GSS_")):
        groups[version].add(name)
if not groups:
    sys.exit("no GSSAPI symbols found")
with open(sys.argv[2], "w") as c:
    for name in sorted(set().union(*groups.values())):
        if name.startswith("gss_"):
            c.write(f"unsigned {name}(void) {{ return 0xd0000u; }}\n")
        else:
            c.write(f"void *{name} = 0;\n")
with open(sys.argv[3], "w") as v:
    for version, names in sorted(groups.items()):
        v.write(version + " {\n  global:\n" + "".join(f"    {n};\n" for n in sorted(names)) + "};\n")
