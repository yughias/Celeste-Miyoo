"""Test images: writes pixels in the game's .data layout. Only the tests need NumPy."""
import struct

import numpy as np


def write_data(rgba, path):
    """Write an (h, w, 4) RGBA array, premultiplied, in the .data layout texconv reads."""
    h, w = rgba.shape[:2]
    a = rgba[..., 3].astype(np.uint32)
    c = (rgba[..., :3].astype(np.uint32) * a[..., None] + 127) // 255
    rec = np.stack([np.ones_like(a), a, c[..., 2], c[..., 1], c[..., 0]], -1).astype(np.uint8).reshape(-1, 5)
    keep = np.ones_like(rec, bool)
    keep[rec[:, 1] == 0, 2:] = False
    path.write_bytes(struct.pack("<iiB", w, h, 1) + rec[keep].tobytes())
