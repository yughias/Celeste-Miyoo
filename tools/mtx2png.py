"""Decode an .mtx texture to PNG on black, for checking conversions. Usage: mtx2png.py IN.mtx OUT.png [X Y W H]"""
import struct, sys, zlib
import numpy as np
d = open(sys.argv[1], "rb").read()
magic, w, h, s, n = struct.unpack_from("<4s4I", d)
assert magic == b"MTX2"
sw, sh = -(-w // s), -(-h // s)
tw, th = -(-sw // 64), -(-sh // 64)
img = np.zeros((th * 64, tw * 64), np.uint32)
for i in range(n):
    o, k = struct.unpack_from("<2I", d, 20 + i * 8)
    f = lambda t, c, at=0: np.frombuffer(d, t, c, o + at)
    if k == 0: continue
    if k == 1: t = np.full(4096, f("<u4", 1)[0])
    elif k == 2: b = f("u1", 2048, 64); t = f("<u4", 16)[np.stack([b & 15, b >> 4], 1).ravel()]
    elif k == 3: t = f("<u4", 256)[f("u1", 4096, 1024)]
    elif k == 4: t = f("<u4", 4096)
    else:
        v = f("<u2", 4096).astype(np.uint32); r, g, b = v >> 11, v >> 5 & 63, v & 31
        t = (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2)
    y, x = i // tw * 64, i % tw * 64
    img[y:y + 64, x:x + 64] = t.reshape(64, 64)
img = img[:sh, :sw]
if len(sys.argv) > 3:
    x, y, cw, ch = map(int, sys.argv[3:7]); img = img[y:y + ch, x:x + cw]
rgb = np.stack([img >> 16 & 255, img >> 8 & 255, img & 255], -1).astype(np.uint8)
H, W = img.shape
chunk = lambda k, b: struct.pack(">I", len(b)) + k + b + struct.pack(">I", zlib.crc32(k + b))
rows = b"".join(b"\0" + r.tobytes() for r in rgb)
open(sys.argv[2], "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
