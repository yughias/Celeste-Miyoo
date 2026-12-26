"""Convert atlas textures and font pages of a game copy with texconv, and summarise the cost.

Usage: convert_textures.py GAME_DIR OUT_DIR TEXCONV
Output keeps the Content/... layout with .mtx files. Sprites on reduced sheets and letters on font pages are only one
pixel apart, so a stored pixel would mix neighbours. They get new places with space between them, and OUT_DIR also gets
the atlas .meta and font .fnt files that say where they are now.
"""
import collections
import concurrent.futures
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
import zlib

ATLASES = "Content/Graphics/Atlases"
FONTS = "Content/Dialog/Fonts"
# Interface art is authored for 1920x1080 and shown at 640x360. End screens are drawn enlarged, so they keep more.
SCALES = collections.defaultdict(lambda: 3, {"Gameplay": 1, "Misc": 1, "Mountain": 4, "Checkpoints": 2, **dict.fromkeys(
    ("CelestialResort", "Cliffside", "Core", "ForsakenCity", "MirrorTemple", "OldSite", "SummitEnd", "SummitIntro",
     "TheFall"), 2)})

# The Miyoo is an Xbox pad to the game, with buttons mapped by position (runtime/sdl2_min.c), so its letters sit elsewhere:
# where the game would draw the Xbox button on the left, draw the picture on the right, which matches the Miyoo's label.
BUTTONS = {"controls/xb1/" + k: "controls/stadia/" + v for k, v in {
    "a": "b", "b": "a", "x": "y", "y": "x", "leftshoulder": "leftshoulder", "rightshoulder": "rightshoulder",
    "lefttrigger": "lefttrigger", "righttrigger": "righttrigger"}.items()}


class Reader:
    def __init__(self, data):
        self.data, self.pos = data, 0

    def take(self, fmt):
        v = struct.unpack_from("<" + fmt, self.data, self.pos)
        self.pos += struct.calcsize("<" + fmt)
        return v

    def text(self):
        n = shift = 0
        while True:
            (b,) = self.take("B")
            n |= (b & 127) << shift
            shift += 7
            if b < 128:
                break
        self.pos += n
        return self.data[self.pos - n:self.pos].decode("utf-8")


def read_meta(path):
    """Return {page name: [(sprite name, (x, y, w, h, offset x, offset y, frame w, frame h), byte position), ...]}."""
    r = Reader(path.read_bytes())
    r.take("i"), r.text(), r.take("i")
    pages = {}
    for _ in range(r.take("h")[0]):
        name = r.text()
        rects = pages.setdefault(name, [])
        for _ in range(r.take("h")[0]):
            sprite, at = r.text(), r.pos
            rects.append((sprite, r.take("8h"), at))
    return pages


CHAR = re.compile(rb"<char\b[^>]*>")


def attribute(tag, name):
    return re.search(rb'\b%s="(-?\d+)"' % name, tag)


def read_font(path):
    """Return (file contents, {page file stem: [(position of the <char> tag, x, y, w, h), ...]}) for a BMFont XML file."""
    data = path.read_bytes()
    pages = {int(p.get("id")): pathlib.PurePath(p.get("file")).stem for p in ET.fromstring(data).iter("page")}
    chars = {stem: [] for stem in pages.values()}
    for m in CHAR.finditer(data):
        at = {k: int(attribute(m[0], k)[1]) for k in (b"x", b"y", b"width", b"height", b"page")}
        chars[pages[at[b"page"]]].append((m.start(), at[b"x"], at[b"y"], at[b"width"], at[b"height"]))
    return data, chars


def place(sizes, scale, width):
    """Put rectangles in rows, tallest first. Return (positions, used width, used height), all multiples of scale."""
    up = lambda v: -(-v // scale) * scale
    gap, where = scale, [None] * len(sizes)
    x = y = row = used = 0
    for i in sorted(range(len(sizes)), key=lambda i: (-sizes[i][1], -sizes[i][0], i)):
        w, h = up(sizes[i][0]) + gap, up(sizes[i][1]) + gap
        if x and x + w > width:
            x, y, row = 0, y + row, 0
        where[i] = (x, y)
        x, row, used = x + w, max(row, h), max(used, x + w)
    return where, used, y + row


def unpack_png(path, out):
    """Unpack a non-interlaced 8-bit PNG for texconv: header, 256 palette entries (RGBA), filtered rows."""
    d = path.read_bytes()
    if d[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    pos, idat, palette, trns = 8, [], b"", b""
    while pos < len(d):
        n, kind = struct.unpack_from(">I4s", d, pos)
        body = d[pos + 8:pos + 8 + n]
        pos += 12 + n
        if kind == b"IHDR": w, h, depth, ctype, _, _, lace = struct.unpack(">IIBBBBB", body)
        elif kind == b"PLTE": palette = body
        elif kind == b"tRNS": trns = body
        elif kind == b"IDAT": idat.append(body)
    if depth != 8 or lace or ctype not in (0, 2, 3, 4, 6):
        raise ValueError(f"{path}: unsupported PNG: depth {depth}, interlace {lace}, type {ctype}")
    entries = b"".join(palette[i * 3:i * 3 + 3].ljust(3, b"\0") + (trns[i:i + 1] or b"\xff") for i in range(256))
    out.write_bytes(b"PNGR" + struct.pack("<III", w, h, ctype) + entries + zlib.decompress(b"".join(idat)))


def main(game, out, tool):
    game, out, tool = pathlib.Path(game), pathlib.Path(out), str(pathlib.Path(tool).resolve())
    src = game / ATLASES
    if not src.is_dir():
        sys.exit(f"no textures found in {src}")
    with tempfile.TemporaryDirectory() as tmp:
        tmp, jobs = pathlib.Path(tmp), []

        def moves_file(w, h, moves):
            if max(w, h) > 8192:
                sys.exit("a rearranged sheet is too large")
            p = tmp / f"moves{len(jobs)}.txt"
            p.write_text(f"{w} {h}\n" + "".join("%d %d %d %d %d %d\n" % m for m in moves))
            return str(p)

        fonts, page_of, moved_chars, in_sheets = {}, {}, {}, set()
        for fnt in sorted((game / FONTS).glob("*.fnt")):
            fonts[fnt], pages = read_font(fnt)
            for page, chars in pages.items():
                if page in page_of:
                    sys.exit(f"font page used twice: {page}")
                page_of[page], moved_chars[page] = fnt, chars

        def place_letters(page, scale):
            """Return the page's new size and moves on the page itself; remember the new places for the .fnt file."""
            chars = moved_chars[page]
            where, w, h = place([c[3:] for c in chars], scale, 2040)
            new.setdefault(page_of[page], []).extend((c[0], *xy) for c, xy in zip(chars, where))
            return w, h, [(*c[1:], *xy) for c, xy in zip(chars, where)]

        new, sheets, buttons = {}, {}, False
        for meta in sorted(src.glob("*.meta")):
            data = bytearray(meta.read_bytes())
            for sheet, sprites in read_meta(meta).items():
                scale = SCALES[sheet.rstrip("0123456789")]
                if scale == 1 or not (src / (sheet + ".data")).is_file():  # otherwise every sprite has a file of its own
                    continue
                letters = {}
                for i, (name, r, _) in enumerate(sprites):
                    page = name.replace("\\", "/").rsplit("/", 1)[-1]
                    if page in page_of:
                        in_sheets.add(page)
                        letters[i] = place_letters(page, scale)
                if len({r[:4] for _, r, _ in sprites}) != len(sprites):
                    print(f"note: {sheet} has sprites that share a place")
                sizes = [letters[i][:2] if i in letters else r[2:4] for i, (_, r, _) in enumerate(sprites)]
                where, w, h = min((place(sizes, scale, n) for n in (4096, 5000, 6000, 7000, 8192)),
                                  key=lambda p: (max(p[1:]) > 8192, p[1] * p[2]))
                moves = []
                for i, ((name, r, at), (nx, ny)) in enumerate(zip(sprites, where)):
                    x, y, sw, sh, ox, oy, fw, fh = r
                    if i not in letters:
                        moves.append((x, y, sw, sh, nx, ny))
                        struct.pack_into("<2h", data, at, nx, ny)
                        continue
                    for gx, gy, gw, gh, lx, ly in letters[i][2]:
                        # letters are placed on the untrimmed page; offsets are minus the trimmed border
                        x0, y0 = max(x, x + gx + ox), max(y, y + gy + oy)
                        x1, y1 = min(x + sw, x + gx + ox + gw), min(y + sh, y + gy + oy + gh)
                        dx, dy = x0 - (x + gx + ox), y0 - (y + gy + oy)
                        if x1 > x0 and y1 > y0:
                            if dx or dy:
                                sys.exit(f"a letter of {name} is cut off")
                            moves.append((x0, y0, x1 - x0, y1 - y0, nx + lx, ny + ly))
                    lw, lh = letters[i][:2]
                    struct.pack_into("<8h", data, at, nx, ny, lw, lh, 0, 0, max(fw, lw), max(fh, lh))
                spots = {name.replace("\\", "/").lower(): at for name, _, at in sprites}
                if meta.stem == "Gui" and any(b in spots for b in BUTTONS):
                    if not all(a in spots and b in spots for a, b in BUTTONS.items()):
                        sys.exit("the pictures of the buttons are not recognised")
                    before = bytes(data)
                    for a, b in BUTTONS.items():
                        data[spots[a]:spots[a] + 16] = before[spots[b]:spots[b] + 16]
                    buttons = True
                sheets[sheet] = moves_file(w, h, moves)
                jobs.append(None)  # keeps the names of the lists apart
            if data != meta.read_bytes():
                dest = out / meta.relative_to(game)
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(data)
        if not buttons:
            sys.exit("the pictures of the buttons were not found")
        for f in sorted(src.rglob("*.data")):
            rel = f.relative_to(src)
            group = rel.parts[0] if len(rel.parts) > 1 else rel.stem.rstrip("0123456789")
            scale = SCALES[group]
            args = [str(scale)]
            if scale > 1 and len(rel.parts) == 1:
                if rel.stem not in sheets:
                    sys.exit(f"no sprite list for {rel}")
                args.append(sheets[rel.stem])
            jobs.append((group, f, out / ATLASES / rel.with_suffix(".mtx"), args))
        for page in page_of:
            png = game / FONTS / (page + ".png")
            if not png.exists():
                if page not in in_sheets:
                    sys.exit(f"font page not found: {page}")
                continue
            if page in in_sheets:
                sys.exit(f"font page found twice: {page}")
            data = tmp / (page + ".data")
            unpack_png(png, data)
            jobs.append(("(fonts)", data, out / FONTS / (page + ".mtx"), ["3", moves_file(*place_letters(page, 3))]))
        for fnt, chars in new.items():
            data, place_of = fonts[fnt], {at: xy for at, *xy in chars}

            def move(m):
                tag = m[0]
                for name, v in zip((b"x", b"y"), place_of[m.start()]):
                    a = attribute(tag, name)
                    tag = tag[:a.start(1)] + b"%d" % v + tag[a.end(1):]
                return tag

            dest = out / fnt.relative_to(game)
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(CHAR.sub(move, data))
        jobs = [j for j in jobs if j]
        for png in sorted((game / "Content").rglob("*.png")):
            rel = png.relative_to(game)
            if rel.parent.as_posix() == FONTS and png.stem in page_of:
                continue
            data = tmp / f"image{len(jobs)}.data"
            unpack_png(png, data)
            jobs.append(("(images)", data, out / rel.with_suffix(".mtx"), ["1"]))
        print(f"fonts: {len(page_of)} pages, inside sheets: {', '.join(sorted(in_sheets)) or 'none'}")

        def convert(job):
            group, f, dest, args = job
            dest.parent.mkdir(parents=True, exist_ok=True)
            r = subprocess.run([tool, str(f), str(dest), *args], capture_output=True, text=True)
            return group, args[0], f, r.stdout.split(), r.stderr.strip()

        groups, failed = {}, []
        with concurrent.futures.ThreadPoolExecutor() as pool:
            for group, scale, f, fields, error in pool.map(convert, jobs):
                if error or len(fields) != 10:
                    failed.append(error or str(f))
                    continue
                w, h, *rest = map(int, fields)
                g = groups.setdefault(group, [scale] + [0] * 10)
                for i, v in enumerate([1, w * h * 4, *rest]):
                    g[i + 1] += v
    names = ("empty", "solid", "pal4", "pal8", "raw", "565", "565a")
    print(f"{'group':18}{'scale':>6}{'files':>6}{'RGBA MB':>9}{'tiled MB':>9}" + "".join(f"{n:>6}" for n in names))
    for name, g in sorted(groups.items(), key=lambda kv: -kv[1][3]):
        print(f"{name:18}{'1/' + g[0]:>6}{g[1]:6}{g[2] / 2**20:9.1f}{g[3] / 2**20:9.1f}" + "".join(f"{v:6}" for v in g[4:]))
    print(f"total {sum(g[3] for g in groups.values()) / 2**20:.1f} MB; converted {len(jobs) - len(failed)} of {len(jobs)}")
    if failed:
        sys.exit("\n".join(failed[:10]))


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:])
