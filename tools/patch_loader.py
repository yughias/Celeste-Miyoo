"""Make a packaged Celeste.exe hand its .data and .png textures to FNA's image loader.

The loader compares a file's extension with ".data", ".png" and ".xnb" in turn, and gives anything else to
Texture2D.FromStream. Pointing the first two comparisons at the existing ".xnb" text sends those files there too,
where libFNA3D opens the converted art. The 64 MB buffer those readers used shrinks to 64 KB, as nothing uses it now.

The game also asks for a full memory clean-up at every death and room change, a stop of about 150 ms on the Miyoo.
Those requests become no-ops; Mono still cleans up on its own, and the requests between scenes stay.
The user's original file is never written.

Usage: patch_loader.py IN.exe OUT.exe
"""
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from inspect_il import Image


def patch(data):
    m = Image(data)
    out, changed = bytearray(data), []
    for i, row in enumerate(m.t[2]):
        if m.text(row[1]) != "VirtualTexture":
            continue
        for k in m.span(i, 5, 6):
            meth = m.t[6][k]
            if m.text(meth[3]) != "Reload" or not meth[0]:
                continue
            start = m.offset(meth[0])
            tiny = data[start] & 3 == 2
            size, start = (data[start] >> 2, start + 1) if tiny else (m.u32(start + 4), start + 12)
            found = {}
            for o in range(start, start + size - 4):
                tok = m.u32(o + 1)
                if data[o] == 0x72 and tok >> 24 == 0x70 and data[o + 5] == 0x28:  # ldstr, then a call
                    found.setdefault(m.token(tok), []).append((o + 1, tok))
            if any(len(found.get(n, [])) != 1 for n in ("'.data'", "'.png'", "'.xnb'")):
                sys.exit("this version of the texture loader is not recognised")
            target = found["'.xnb'"][0][1]
            for n in ("'.data'", "'.png'"):
                struct.pack_into("<I", out, found[n][0][0], target)
                changed.append(n)
    if len(changed) != 2:
        sys.exit("texture loader not found")
    cleanups = buffers = 0
    for i, row in enumerate(m.t[2]):
        for k in m.span(i, 5, 6):
            meth = m.t[6][k]
            where = m.text(row[1]), m.text(meth[3])
            if not meth[0]:
                continue
            start = m.offset(meth[0])
            tiny = data[start] & 3 == 2
            size, start = (data[start] >> 2, start + 1) if tiny else (m.u32(start + 4), start + 12)
            if where == ("Level", "Reload") or (where[0].startswith("<TransitionRoutine>") and where[1] == "MoveNext"):
                for o in range(start, start + size - 4):
                    tok = m.u32(o + 1)
                    if data[o] == 0x28 and tok >> 24 == 0x0A and m.token(tok) == "GC::Collect":
                        out[o:o + 5] = bytes(5)  # nop
                        cleanups += 1
            elif where == ("VirtualTexture", ".cctor"):
                big = b"\x20" + struct.pack("<I", 64 << 20)
                if data[start:start + size].count(big) == 1:
                    struct.pack_into("<I", out, data.index(big, start) + 1, 64 << 10)
                    buffers += 1
    if (cleanups, buffers) != (2, 1):
        sys.exit(f"unexpected game code: {cleanups} clean-up requests, {buffers} buffers")
    return bytes(out)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    if pathlib.Path(sys.argv[1]).resolve() == pathlib.Path(sys.argv[2]).resolve():
        sys.exit("refusing to overwrite the original")
    pathlib.Path(sys.argv[2]).write_bytes(patch(pathlib.Path(sys.argv[1]).read_bytes()))
